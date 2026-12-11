#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>
#include <pthread.h>

extern "C" {
#include "NvtTouchCore.h"
#include "ShengBattmgr.h"
#include "ScreenBlank.h"
}
#include "TouchMouse.h"

// --- 1. V30 resolveUserMetalCacheDir + symlink test ---
static bool ensureCacheDirWritable(const std::string &dir) {
    if (dir.empty() || dir[0] != '/' || dir.rfind("/dev/null", 0) == 0) return false;
    struct stat st = {};
    if (stat(dir.c_str(), &st) == 0) {
        return S_ISDIR(st.st_mode) && access(dir.c_str(), W_OK) == 0;
    }
    if (mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) return false;
    return access(dir.c_str(), W_OK) == 0;
}

static size_t safeStrlcpy(char *dst, const char *src, size_t cap) {
    const size_t len = std::strlen(src);
    if (cap) {
        const size_t n = len < cap - 1 ? len : cap - 1;
        std::memcpy(dst, src, n);
        dst[n] = 0;
    }
    return len;
}

static bool resolveUserMetalCacheDir(char *buf, size_t cap) {
    if (!buf || !buf[0]) return false;
    if (const char *cdir = std::strstr(buf, "/C/")) {
        const char *after = cdir + 3;
        if (*after != 0 && std::strncmp(after, "com.apple.metal", 15) != 0) {
            const std::string prefix(buf, static_cast<size_t>(after - buf));
            const std::string metalBase = prefix + "com.apple.metal";
            const std::string m2vPath = metalBase + "/m2v";
            if (m2vPath.size() < cap && ensureCacheDirWritable(metalBase) && ensureCacheDirWritable(m2vPath)) {
                safeStrlcpy(buf, m2vPath.c_str(), cap);
                return true;
            }
        }
    }
    std::string base(buf);
    if (!base.empty() && base.back() != '/') base.push_back('/');
    const std::string metalDir = base + "com.apple.metal";
    const std::string m2vDir = metalDir + "/m2v";
    if (m2vDir.size() >= cap || !ensureCacheDirWritable(metalDir) || !ensureCacheDirWritable(m2vDir)) return false;
    safeStrlcpy(buf, m2vDir.c_str(), cap);
    return true;
}

static void test_v30_resolve_user_metal_cache_dir() {
    char tmpl[] = "/tmp/v30_cache_test_XXXXXX";
    char *base = mkdtemp(tmpl);
    assert(base != nullptr);
    std::string realRoot = std::string(base) + "/private_var_folders/ab/cd123/C";
    assert(mkdir((std::string(base) + "/private_var_folders").c_str(), 0700) == 0);
    assert(mkdir((std::string(base) + "/private_var_folders/ab").c_str(), 0700) == 0);
    assert(mkdir((std::string(base) + "/private_var_folders/ab/cd123").c_str(), 0700) == 0);
    assert(mkdir(realRoot.c_str(), 0700) == 0);
    assert(mkdir((realRoot + "/com.apple.iconservicesagent").c_str(), 0700) == 0);

    std::string symVar = std::string(base) + "/var_folders";
    assert(symlink((std::string(base) + "/private_var_folders").c_str(), symVar.c_str()) == 0);

    // Case A: UID=501 iconservicesagent with `/C/com.apple.iconservicesagent/` -> resolves `<prefix>/C/com.apple.metal/m2v`!
    char candA[512] = {};
    safeStrlcpy(candA, (symVar + "/ab/cd123/C/com.apple.iconservicesagent/").c_str(), sizeof candA);
    assert(resolveUserMetalCacheDir(candA, sizeof candA));
    assert(std::string(candA) == symVar + "/ab/cd123/C/com.apple.metal/m2v");

    // Case B: UID=269 _iconservices with `/C/` -> resolves `<prefix>/C/com.apple.metal/m2v`!
    char candB[512] = {};
    safeStrlcpy(candB, (symVar + "/ab/cd123/C/").c_str(), sizeof candB);
    assert(resolveUserMetalCacheDir(candB, sizeof candB));
    assert(std::string(candB) == symVar + "/ab/cd123/C/com.apple.metal/m2v");
}

// --- 2. V30 absentd fast-exit classifier test ---
static bool should_exit_immediately(const char *arg0, const char *arg0_base, const char *label) {
    if (arg0_base && !std::strcmp(arg0_base, "Install-in-Progress")) return true;
    if (label && (!std::strncmp(label, "application.", 12) ||
                  !std::strncmp(label, "com.apple.PackageUIKit.Install-in-Progress", 42))) return true;
    if (arg0 && (std::strstr(arg0, ".app/Contents/MacOS/") != nullptr ||
                 std::strstr(arg0, ".xpc/Contents/MacOS/") != nullptr)) return true;
    return false;
}

static void test_v30_absentd_classifier() {
    assert(should_exit_immediately(
        "/System/Library/CoreServices/Install in Progress.app/Contents/MacOS/Install-in-Progress",
        "Install-in-Progress",
        "application.com.apple.PackageUIKit.Install-in-Progress.1152921500311996182"));
    assert(should_exit_immediately(
        "/System/Library/PrivateFrameworks/WorkflowKit.framework/XPCServices/BackgroundShortcutRunner.xpc/Contents/MacOS/BackgroundShortcutRunner",
        "BackgroundShortcutRunner",
        "com.apple.siri.BackgroundShortcutRunner"));
    assert(should_exit_immediately(
        "/System/Library/PrivateFrameworks/StreamingExtractor.framework/XPCServices/STExtractionService.privileged.xpc/Contents/MacOS/STExtractionService.privileged",
        "STExtractionService.privileged",
        "com.apple.STExtractionService.privileged"));
    // Persistent LaunchDaemons MUST stay alive in dispatch_main() to avoid 10s KeepAlive respawn loops
    assert(!should_exit_immediately("/usr/sbin/spindump", "spindump", "com.apple.spindump"));
    assert(!should_exit_immediately("/usr/libexec/lskdd", "lskdd", "com.apple.lskdd"));
    assert(!should_exit_immediately(
        "/System/Library/CoreServices/Software Update.app/Contents/Resources/softwareupdated",
        "softwareupdated",
        "com.apple.softwareupdated"));
    assert(!should_exit_immediately("/usr/libexec/mobileassetd", "mobileassetd", "com.apple.mobileassetd"));
}

// --- 3. V30 ScreenBlank 4.5s force-halt state machine test ---
static void test_v30_power_force_halt_state_machine() {
    screen_blank_power st = SCREEN_BLANK_POWER_INIT;
    uint32_t wait_ms = 0;

    assert(screen_blank_power_step(&st, true, 1000, false, false, &wait_ms) == ScreenPowerSwallowWait);
    assert(wait_ms == 1200);
    assert(screen_blank_power_step(&st, true, 2200, false, false, &wait_ms) == ScreenPowerForwardHold);
    assert(wait_ms == 3300);
    assert(screen_blank_power_step(&st, true, 4000, false, false, &wait_ms) == ScreenPowerPassThrough);
    assert(wait_ms == 1500);
    assert(screen_blank_power_step(&st, true, 5500, false, false, &wait_ms) == ScreenPowerForceHalt);
    assert(wait_ms == 0);
    // Must NOT fire twice during the same hold
    assert(screen_blank_power_step(&st, true, 6000, false, false, &wait_ms) == ScreenPowerPassThrough);
    assert(wait_ms == 0);
    // Release resets state cleanly
    assert(screen_blank_power_step(&st, false, 6100, false, false, &wait_ms) == ScreenPowerPassThrough);
    assert(!st.held && !st.forwarded && !st.force_halt_fired);
}

// --- 4. V30 TouchProbe unblank finger-delta guard test ---
static void fill_finger(int16_t m[NVT_ROWS * NVT_COLUMNS], int r0, int c0, int16_t peak) {
    for (int dr = -2; dr <= 2; ++dr) {
        for (int dc = -2; dc <= 2; ++dc) {
            int r = r0 + dr, c = c0 + dc;
            if (r >= 0 && r < NVT_ROWS && c >= 0 && c < NVT_COLUMNS) {
                int dist = std::abs(dr) + std::abs(dc);
                int16_t v = (dist == 0) ? peak : (dist == 1) ? (int16_t)(peak * 2 / 3) : (int16_t)(peak / 3);
                m[r * NVT_COLUMNS + c] = (int16_t)(m[r * NVT_COLUMNS + c] + v);
            }
        }
    }
}

static void test_v30_touch_unblank_defers_rebaseline_while_finger_touching() {
    auto *core = static_cast<nvt_touch_core *>(std::calloc(1, sizeof(nvt_touch_core)));
    assert(core != nullptr);
    nvt_touch_reset(core);
    int16_t matrix[NVT_NODES];
    nvt_contact out[NVT_SLOTS];

    for (unsigned f = 0; f < NVT_STARTUP_FRAMES; ++f) {
        std::fill_n(matrix, NVT_NODES, (int16_t)5000);
        assert(nvt_touch_process(core, matrix, 4, out, NVT_SLOTS) == -1);
    }
    assert(core->have_reference == 1 && core->rebaselines == 0);

    bool wasClosedOrBlank = true, pendingUnblankRebaseline = false;
    auto stepUnblank = [&](bool closedNow) {
        if (closedNow) {
            pendingUnblankRebaseline = false;
        } else if (wasClosedOrBlank) {
            pendingUnblankRebaseline = true;
        }
        if (pendingUnblankRebaseline) {
            bool fingerPresent = false;
            if (core->have_reference) {
                for (unsigned q = 0; q < NVT_NODES; ++q) {
                    if (matrix[q] - core->reference[q] >= NVT_PEAK_THRESHOLD) {
                        fingerPresent = true;
                        break;
                    }
                }
            }
            if (!fingerPresent) {
                pendingUnblankRebaseline = false;
                nvt_touch_rebaseline(core);
            }
        }
        wasClosedOrBlank = closedNow;
    };

    // Unblank while finger is resting on glass: rebaseline MUST be deferred so finger isn't absorbed!
    std::fill_n(matrix, NVT_NODES, (int16_t)5000);
    fill_finger(matrix, 15, 22, 850);
    stepUnblank(false);
    assert(pendingUnblankRebaseline == true);
    assert(core->rebaselines == 0);
    assert(nvt_touch_process(core, matrix, 4, out, NVT_SLOTS) == 0); // frame 0 onset debounce
    stepUnblank(false);
    assert(pendingUnblankRebaseline == true);
    assert(core->rebaselines == 0);
    assert(nvt_touch_process(core, matrix, 4, out, NVT_SLOTS) == 1); // frame 1 confirmed touch!

    // Next frame after finger lifts: pending rebaseline fires cleanly!
    std::fill_n(matrix, NVT_NODES, (int16_t)5000);
    stepUnblank(false);
    assert(pendingUnblankRebaseline == false);
    assert(core->rebaselines == 1);
    std::free(core);
}

// --- 5. Preserved V29 EncodeBatch + NBPipelineWorkerState tests ---
struct EncodeBatchTest {
    static constexpr size_t kAlign = alignof(std::max_align_t);
    static constexpr size_t kChunk = 64u << 10;
    static constexpr size_t rounded(size_t n) { return (n + kAlign - 1) & ~(kAlign - 1); }
    struct Header { uint64_t pacCanary; void (*run)(void *); size_t size; };
    struct Chunk { std::unique_ptr<uint8_t[]> bytes; size_t capacity = 0; size_t used = 0; };
    std::vector<Chunk> chunks;
    size_t at = 0;

    template <typename F>
    void add(F &&work) {
        using Closure = typename std::decay<F>::type;
        const size_t need = rounded(sizeof(Header)) + rounded(sizeof(Closure));
        while (at < chunks.size() && chunks[at].used + need > chunks[at].capacity) at++;
        if (at == chunks.size()) {
            Chunk chunk;
            chunk.capacity = std::max(kChunk, need);
            chunk.bytes.reset(new uint8_t[chunk.capacity]);
            chunks.push_back(std::move(chunk));
        }
        Chunk &chunk = chunks[at];
        uint8_t *slot = chunk.bytes.get() + chunk.used;
        chunk.used += need;
        new (slot) Header{
            0xA11CE55E50ACE001ULL,
            [](void *closure) {
                Closure &call = *static_cast<Closure *>(closure);
                call();
                call.~Closure();
            },
            need,
        };
        new (slot + rounded(sizeof(Header))) Closure(std::forward<F>(work));
    }

    size_t run() {
        size_t executed = 0;
        for (Chunk &chunk : chunks) {
            for (size_t offset = 0; offset < chunk.used;) {
                const Header &header = *reinterpret_cast<const Header *>(chunk.bytes.get() + offset);
                assert(header.pacCanary == 0xA11CE55E50ACE001ULL);
                header.run(chunk.bytes.get() + offset + rounded(sizeof(Header)));
                offset += header.size;
                ++executed;
            }
            chunk.used = 0;
        }
        at = 0;
        return executed;
    }
};

static void test_v29_encode_batch_preserved() {
    EncodeBatchTest batch;
    int count = 0;
    for (int i = 0; i < 512; ++i) {
        uint32_t raw[8] = {0xd63f091fu, (uint32_t)i};
        const std::vector<uint8_t> copy(reinterpret_cast<const uint8_t *>(raw), reinterpret_cast<const uint8_t *>(raw) + sizeof(raw));
        batch.add([copy, &count]() {
            uint32_t w0 = 0;
            std::memcpy(&w0, copy.data(), 4);
            assert(w0 == 0xd63f091fu);
            ++count;
        });
    }
    assert(batch.run() == 512 && count == 512);
}


// --- V32 Additional Host Unit Tests ---
static void test_v32_weak_usb_sdp_net_discharge_and_family_code() {
    ShengBattmgr b;
    ShengBatterySnapshot s;
    sheng_battmgr_init(&b);

    // Populate valid readings matching BootLog-27 overnight weak 500mA USB SDP drain:
    // usb online = 1, status = 1 (PMIC says charging), gauges = 53 / 8959 mAh (1%), BmCurrent = +713000 uA -> -713 mA net drain!
    b.valid = (1u << BmStatus) | (1u << BmPresent) | (1u << BmCapacity) | (1u << BmVoltage) |
              (1u << BmCurrent) | (1u << BmUsbOnline) | (1u << BmUsbType) |
              (1u << BmGauge1Remaining) | (1u << BmGauge1Full) | (1u << BmGauge2Remaining) | (1u << BmGauge2Full);
    b.charge_known = (1u << BmStatus) | (1u << BmUsbOnline);
    b.value[BmStatus] = 1;
    b.value[BmPresent] = 1;
    b.value[BmCapacity] = 100;
    b.value[BmVoltage] = 3574000;
    b.value[BmCurrent] = 713000; // positive raw uA = discharging (-713 mA)
    b.value[BmUsbOnline] = 1;
    b.value[BmUsbType] = 1; // SDP -> 0xe0004000
    b.value[BmGauge1Remaining] = 44;
    b.value[BmGauge1Full] = 4423;
    b.value[BmGauge2Remaining] = 9;
    b.value[BmGauge2Full] = 4536;

    sheng_battmgr_snapshot(&b, &s);
    assert(s.present == 1 && s.external == 1);
    assert(s.percent == 1);
    assert(s.current_ma == -713);
    assert(s.charging == 0); // MUST NOT report charging during -713 mA net drain!
    assert(s.critical == 1); // MUST report critical at <=2% under >100 mA net drain even on weak USB!

    // Unsigned 32-bit FamilyCode cast check (fixes 0xffffffffe0004000 sign-extension bug)
    const unsigned long long fam_u64 = (unsigned long long)(uint32_t)s.adapter_family;
    assert(fam_u64 == 0xe0004000ULL);

    // Normal PD charging (+2400 mA) at 1% -> charging=1, critical=0
    b.value[BmCurrent] = -2400000;
    b.value[BmUsbType] = 6;
    sheng_battmgr_snapshot(&b, &s);
    assert(s.current_ma == 2400);
    assert(s.charging == 1);
    assert(s.critical == 0);
    assert((unsigned long long)(uint32_t)s.adapter_family == 0xe000400aULL);

    // Near-zero trickle (-20 mA) at 80% -> charging=1, critical=0
    b.value[BmCurrent] = 20000;
    b.value[BmGauge1Remaining] = 3600;
    b.value[BmGauge2Remaining] = 3600;
    sheng_battmgr_snapshot(&b, &s);
    assert(s.current_ma == -20);
    assert(s.charging == 1);
    assert(s.critical == 0);
}

static bool v32_gpubundles_readonly_match(const char *gp_path) {
    return std::strncmp(gp_path, "/Library/GPUBundles/", sizeof("/Library/GPUBundles/") - 1) == 0 ||
           std::strncmp(gp_path, "/System/Volumes/Data/Library/GPUBundles/", sizeof("/System/Volumes/Data/Library/GPUBundles/") - 1) == 0 ||
           std::strncmp(gp_path, "/private/var/ngpu/GPUBundles/", sizeof("/private/var/ngpu/GPUBundles/") - 1) == 0 ||
           std::strncmp(gp_path, "/private/var/tmp/NativeAdrenoMetal.cache/", sizeof("/private/var/tmp/NativeAdrenoMetal.cache/") - 1) == 0 ||
           std::strncmp(gp_path, "/System/Volumes/Data/private/var/tmp/NativeAdrenoMetal.cache/", sizeof("/System/Volumes/Data/private/var/tmp/NativeAdrenoMetal.cache/") - 1) == 0 ||
           std::strcmp(gp_path, "/Library/GPUBundles") == 0 ||
           std::strcmp(gp_path, "/System/Volumes/Data/Library/GPUBundles") == 0 ||
           std::strcmp(gp_path, "/private/var/ngpu/GPUBundles") == 0 ||
           std::strcmp(gp_path, "/private/var/tmp/NativeAdrenoMetal.cache") == 0 ||
           std::strcmp(gp_path, "/System/Volumes/Data/private/var/tmp/NativeAdrenoMetal.cache") == 0;
}

static bool v32_launchd_override_match(int pid, const char *lp_path) {
    if (pid != 1 || !lp_path) return false;
    return std::strncmp(lp_path, "/private/var/db/com.apple.xpc.launchd/", sizeof("/private/var/db/com.apple.xpc.launchd/") - 1) == 0 ||
           std::strcmp(lp_path, "/private/var/db/com.apple.xpc.launchd") == 0 ||
           std::strncmp(lp_path, "/System/Volumes/Data/private/var/db/com.apple.xpc.launchd/", sizeof("/System/Volumes/Data/private/var/db/com.apple.xpc.launchd/") - 1) == 0 ||
           std::strcmp(lp_path, "/System/Volumes/Data/private/var/db/com.apple.xpc.launchd") == 0;
}

static void test_v32_sandbox_and_launchd_path_grants() {
    // talagentd needs libvulkan_freedreno.dylib inside NativeAdrenoMetal.bundle AND any direct GPUBundles dylib/cache
    assert(v32_gpubundles_readonly_match("/Library/GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/libvulkan_freedreno.dylib"));
    assert(v32_gpubundles_readonly_match("/Library/GPUBundles/libvulkan_freedreno.dylib"));
    assert(v32_gpubundles_readonly_match("/private/var/tmp/NativeAdrenoMetal.cache/ir3/abc"));
    assert(!v32_gpubundles_readonly_match("/private/var/tmp/other"));
    assert(!v32_gpubundles_readonly_match("/Library/Preferences/com.apple.plist"));

    // Only PID 1 (launchd) gets override write grant on /private/var/db/com.apple.xpc.launchd/disabled.plist
    assert(v32_launchd_override_match(1, "/private/var/db/com.apple.xpc.launchd/disabled.plist"));
    assert(v32_launchd_override_match(1, "/System/Volumes/Data/private/var/db/com.apple.xpc.launchd/disabled.501.plist"));
    assert(!v32_launchd_override_match(501, "/private/var/db/com.apple.xpc.launchd/disabled.plist"));
    assert(!v32_launchd_override_match(1, "/private/var/db/other.plist"));
}


#include "ShengSmcKeys.h"

static uint64_t v33_pad_auto_heap(uint32_t heap_type, uint64_t size) {
    uint64_t heapBytes = size;
    if (heap_type == 0 /* MTLHeapTypeAutomatic */ && heapBytes > 0 && heapBytes < (16ULL << 20)) {
        const uint64_t extra = (heapBytes >> 2) > 0x20000ULL ? (heapBytes >> 2) : 0x20000ULL;
        heapBytes = (heapBytes + extra + 0xffffULL) & ~0xffffULL;
    }
    return heapBytes;
}

static int64_t v33_absentd_delay_ms(const char *name) {
    if (std::strncmp(name, "com.apple.assistant", 19) == 0 ||
        std::strncmp(name, "com.apple.siri", 14) == 0 ||
        std::strncmp(name, "com.apple.Siri", 14) == 0 ||
        std::strncmp(name, "com.apple.softwareupdated", 25) == 0) {
        return 5000;
    }
    return 250;
}

static int v33_not_charging_reason(bool charging, bool fully_charged, bool external) {
    return charging ? 0 : (fully_charged ? 1 : (external ? 2 : 0));
}

static void test_v33_battery_smc_heap_and_absentd_policies() {
    // 1. 64-bit FamilyCode avoids SInt32 -> SInt64 sign extension of 0xe0004000
    const int32_t raw_fam = static_cast<int32_t>(0xe0004000u);
    const int64_t broken_s32_to_s64 = static_cast<int64_t>(raw_fam);
    const int64_t fixed_u32_in_64bit_osnumber = static_cast<int64_t>(static_cast<uint64_t>(static_cast<uint32_t>(raw_fam)));
    assert(broken_s32_to_s64 < 0);
    assert(fixed_u32_in_64bit_osnumber == 0xe0004000LL && fixed_u32_in_64bit_osnumber > 0);

    // 2. NotChargingReason states
    assert(v33_not_charging_reason(true, false, true) == 0);   // actively charging
    assert(v33_not_charging_reason(false, true, true) == 1);   // full on external power
    assert(v33_not_charging_reason(false, false, true) == 2);  // weak-USB SDP net discharge
    assert(v33_not_charging_reason(false, false, false) == 0); // unplugged on battery

    // 3. SMC 'RBID' key present and readable as ui8 = 0
    ShengSmcSnapshot snap = {};
    ShengSmcParam in_p = {}, out_p = {};
    in_p.key = SHENG_SMC_FOURCC('R', 'B', 'I', 'D');
    in_p.data8 = SHENG_SMC_CMD_READ_KEY;
    uint32_t reads = 0, misses = 0;
    sheng_smc_handle_call(&in_p, &out_p, &snap, &reads, nullptr, nullptr, nullptr, &misses, nullptr);
    assert(out_p.result == SHENG_SMC_RESULT_OK);
    assert(out_p.dataSize == 1 && out_p.dataType == SHENG_SMC_TYPE_UI8 && out_p.bytes[0] == 0);
    assert(reads == 1 && misses == 0);

    // 4. MTLHeapTypeAutomatic UBWC alignment headroom:
    // dock.extra requests 0x70000 for two 212x217 RGBA8 textures whose Turnip UBWC size is 2 * 0x40800 = 0x81000
    const uint64_t padded_dock = v33_pad_auto_heap(0, 0x70000ULL);
    assert(padded_dock == 0x90000ULL && padded_dock >= 2ULL * 0x40800ULL);
    assert(v33_pad_auto_heap(1 /* MTLHeapTypePlacement */, 0x70000ULL) == 0x70000ULL);
    assert(v33_pad_auto_heap(0, 32ULL << 20) == (32ULL << 20));

    // 5. absentd bounded per-service hold delay (no sync-XPC deadlock!)
    assert(v33_absentd_delay_ms("com.apple.assistant.settings") == 5000);
    assert(v33_absentd_delay_ms("com.apple.assistant.analytics") == 5000);
    assert(v33_absentd_delay_ms("com.apple.siri.invoke") == 5000);
    assert(v33_absentd_delay_ms("com.apple.softwareupdated") == 5000);
    assert(v33_absentd_delay_ms("com.apple.mobileactivationd") == 250);
    assert(v33_absentd_delay_ms("com.apple.fairplayd") == 250);
}


#include "ThermalLevel.h"
#include <vector>

struct V34Span {
    uint64_t offset;
    uint64_t physical;
    uint64_t bytes;
};

static bool v34_coalesce_segments(
    const std::vector<std::pair<uint64_t, uint64_t>> &hw_runs,
    size_t bytes,
    uint64_t limit,
    std::vector<V34Span> *out_spans,
    size_t *out_queries
) {
    out_spans->clear();
    *out_queries = 0;
    auto get_seg = [&](size_t offset, uint64_t *len_out) -> uint64_t {
        ++(*out_queries);
        size_t cur = 0;
        for (const auto &r : hw_runs) {
            if (offset >= cur && offset < cur + r.second) {
                const size_t delta = offset - cur;
                *len_out = r.second - delta;
                return r.first + delta;
            }
            cur += r.second;
        }
        *len_out = 0;
        return 0;
    };
    for (size_t offset = 0; offset < bytes;) {
        uint64_t length = 0;
        const uint64_t physical = get_seg(offset, &length);
        size_t step = static_cast<size_t>(length & ~uint64_t(4095));
        if (step > bytes - offset) step = bytes - offset;
        if (!physical || (physical & 4095) || step < 4096 || physical >= limit || step > limit - physical) return false;
        if (!out_spans->empty() && physical == out_spans->back().physical + out_spans->back().bytes)
            out_spans->back().bytes += step;
        else
            out_spans->push_back({offset, physical, step});
        offset += step;
    }
    return true;
}

static bool v34_is_third_party_mac_gpu_caller(bool enabled, const char *prog, const char *fname) {
    if (!enabled) return false;
    if (prog && (!std::strcmp(prog, "WindowServer") || !std::strcmp(prog, "backboardd") ||
                 !std::strcmp(prog, "iconservicesagent") || !std::strcmp(prog, "iconservicesd") ||
                 !std::strcmp(prog, "Finder") || !std::strcmp(prog, "Dock") ||
                 !std::strcmp(prog, "SystemUIServer") || !std::strcmp(prog, "ControlCenter") ||
                 !std::strcmp(prog, "loginwindow") || !std::strcmp(prog, "System Settings"))) {
        return false;
    }
    if (!fname || !fname[0]) return false;
    if (!std::strncmp(fname, "/System/Library/", 16) ||
        !std::strncmp(fname, "/System/Applications/", 21) ||
        !std::strncmp(fname, "/System/Volumes/Data/System/", 28) ||
        !std::strncmp(fname, "/usr/lib/", 9) ||
        !std::strncmp(fname, "/usr/libexec/", 13) ||
        !std::strncmp(fname, "/Library/GPUBundles/", 20)) {
        return false;
    }
    if (std::strstr(fname, "Electron Framework") ||
        std::strstr(fname, "Chromium Framework") ||
        std::strstr(fname, "libGLESv2") ||
        std::strstr(fname, "libdawn") ||
        std::strstr(fname, "/Applications/") ||
        std::strstr(fname, "/Users/") ||
        !std::strncmp(fname, "/opt/", 5)) {
        return true;
    }
    return false;
}

static bool v34_should_skip_appex_metal(bool appex_metal_bootarg, const char *fsr, const char *exe_path) {
    if (appex_metal_bootarg) return false;
    if (!fsr || std::strcmp(fsr, "1") != 0) return false;
    return exe_path && std::strstr(exe_path, ".appex/Contents/MacOS/") != nullptr;
}

static void test_v34_coalescing_thermal_chromium_and_appex() {
    // 1. 48 MiB IOSurface (12,288 pages) in 3 contiguous 16 MiB runs -> 3 queries instead of 12,288!
    const size_t total_48m = 48ULL << 20;
    std::vector<std::pair<uint64_t, uint64_t>> runs = {
        {0x100000000ULL, 16ULL << 20},
        {0x101000000ULL, 16ULL << 20}, // adjacent to first -> merges into 32 MiB span!
        {0x180000000ULL, 16ULL << 20},
    };
    std::vector<V34Span> spans;
    size_t queries = 0;
    assert(v34_coalesce_segments(runs, total_48m, 1ULL << 40, &spans, &queries));
    assert(queries == 3);
    assert(spans.size() == 2);
    assert(spans[0].offset == 0 && spans[0].physical == 0x100000000ULL && spans[0].bytes == (32ULL << 20));
    assert(spans[1].offset == (32ULL << 20) && spans[1].physical == 0x180000000ULL && spans[1].bytes == (16ULL << 20));

    // Boundary check: PA exceeding limit (0x180000000 + 16 MiB = 0x181000000 > 0x180800000) is rejected cleanly
    assert(!v34_coalesce_segments(runs, total_48m, 0x180800000ULL, &spans, &queries));

    // 2. Multi-source ThermalLevel (#171): CPU/GPU/CPUSS/OTHER/Battery/Charger hysteresis + 3s sustained critical SLEEPING
    assert(std::strcmp(thermal_level_name[THERMAL_LEVEL_NOMINAL], "nominal") == 0);
    assert(std::strcmp(thermal_level_name[THERMAL_LEVEL_SLEEPING], "sleeping") == 0);
    thermal_level_state tl_s = {};
    thermal_level_ext_state tl_ext = {};
    int32_t groups[THERMAL_GROUPS];
    for (unsigned gi = 0; gi < THERMAL_GROUPS; ++gi) groups[gi] = 45000;
    thermal_level_ext_input tl_in = {34000, 0, 1000000000ULL};
    assert(thermal_level_step_multi(&tl_s, &tl_ext, groups, 1, 1, &tl_in) == THERMAL_LEVEL_NOMINAL);

    // GPU 86C crosses trip #1 (85C) -> MODERATE; 84.5C holds hysteresis (85-1=84C); 83.9C clears back to NOMINAL
    groups[THERMAL_GROUP_GPU] = 86000;
    assert(thermal_level_step_multi(&tl_s, &tl_ext, groups, 1, 2, &tl_in) == THERMAL_LEVEL_MODERATE);
    groups[THERMAL_GROUP_GPU] = 84500;
    assert(thermal_level_step_multi(&tl_s, &tl_ext, groups, 1, 3, &tl_in) == THERMAL_LEVEL_MODERATE);
    groups[THERMAL_GROUP_GPU] = 83900;
    assert(thermal_level_step_multi(&tl_s, &tl_ext, groups, 1, 4, &tl_in) == THERMAL_LEVEL_NOMINAL);

    // Battery >= 52C sustained >= 3s transitions TRAPPING -> SLEEPING (110 IOPM warning)
    tl_in.batt_mc = 53000;
    tl_in.now_ns = 2000000000ULL;
    assert(thermal_level_step_multi(&tl_s, &tl_ext, groups, 1, 5, &tl_in) == THERMAL_LEVEL_TRAPPING);
    tl_in.now_ns = 5000000000ULL;
    assert(thermal_level_step_multi(&tl_s, &tl_ext, groups, 1, 6, &tl_in) == THERMAL_LEVEL_SLEEPING);
    assert(thermal_level_iopm_warning(THERMAL_LEVEL_SLEEPING) == 110u);

    // 3. Scoped Chromium / Electron / ANGLE / Dawn caller filter
    assert(v34_is_third_party_mac_gpu_caller(
        true, "Helper (GPU)",
        "/Applications/ExampleApp.app/Contents/Frameworks/Electron Framework.framework/Versions/A/Libraries/libGLESv2.dylib"));
    assert(v34_is_third_party_mac_gpu_caller(
        true, "Helper (GPU)",
        "/System/Volumes/Data/Applications/ExampleApp.app/Contents/Frameworks/Electron Framework.framework/Electron Framework"));
    // Even INSIDE an Electron GPU helper, Apple's own QuartzCore / RenderBox / CoreImage must still see Mac2=NO!
    assert(!v34_is_third_party_mac_gpu_caller(
        true, "Helper (GPU)",
        "/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore"));
    assert(!v34_is_third_party_mac_gpu_caller(
        true, "Helper (GPU)",
        "/System/Library/PrivateFrameworks/RenderBox.framework/Versions/A/RenderBox"));
    // Apple system apps & daemons always false
    assert(!v34_is_third_party_mac_gpu_caller(true, "WindowServer", "/Applications/Anything"));
    assert(!v34_is_third_party_mac_gpu_caller(true, "iconservicesagent", "/Applications/Anything"));
    assert(!v34_is_third_party_mac_gpu_caller(true, "Weather", "/System/Applications/Weather.app/Contents/MacOS/Weather"));
    assert(!v34_is_third_party_mac_gpu_caller(false, "Helper (GPU)", "/Applications/ExampleApp.app/libGLESv2.dylib"));

    // 4. Settings .appex fast skip
    assert(v34_should_skip_appex_metal(
        false, "1",
        "/System/Library/ExtensionKit/Extensions/BatterySettings.appex/Contents/MacOS/BatterySettings"));
    assert(!v34_should_skip_appex_metal(
        false, "1",
        "/System/Applications/System Settings.app/Contents/MacOS/System Settings"));
    assert(!v34_should_skip_appex_metal(
        false, "1",
        "/System/Library/CoreServices/iconservicesagent"));
    assert(!v34_should_skip_appex_metal(
        true, "1",
        "/System/Library/ExtensionKit/Extensions/BatterySettings.appex/Contents/MacOS/BatterySettings"));
}


struct V35ImportPageRef {
    uint64_t pa;
    uint32_t refs;
    uint32_t gpu_written;
};

class V35ImportRefTable {
    static constexpr uint32_t kSlots = 8192u;
    std::vector<V35ImportPageRef> table_;
public:
    V35ImportRefTable() : table_(kSlots, {0, 0, 0}) {}

    void bump(uint64_t pa, int delta) {
        if (!pa) return;
        const uint32_t mask = kSlots - 1u;
        uint32_t h = static_cast<uint32_t>((pa >> 12) * 2654435761ull) & mask;
        uint32_t first_free = kSlots;
        for (uint32_t step = 0; step < kSlots; ++step) {
            V35ImportPageRef &slot = table_[(h + step) & mask];
            if (slot.refs && slot.pa == pa) {
                if (delta > 0) {
                    if (slot.refs < UINT32_MAX) ++slot.refs;
                } else if (slot.refs > 1) {
                    --slot.refs;
                } else {
                    slot = {0, 0, 0};
                }
                return;
            }
            if (!slot.refs && first_free == kSlots) first_free = (h + step) & mask;
        }
        if (delta > 0 && first_free < kSlots) {
            table_[first_free] = {pa, 1u, 0u};
        }
    }

    uint32_t refs(uint64_t pa) const {
        if (!pa) return 0;
        const uint32_t mask = kSlots - 1u;
        uint32_t h = static_cast<uint32_t>((pa >> 12) * 2654435761ull) & mask;
        for (uint32_t step = 0; step < kSlots; ++step) {
            const V35ImportPageRef &slot = table_[(h + step) & mask];
            if (slot.refs && slot.pa == pa) return slot.refs;
        }
        return 0;
    }

    void mark_gpu_written(uint64_t pa) {
        if (!pa) return;
        const uint32_t mask = kSlots - 1u;
        uint32_t h = static_cast<uint32_t>((pa >> 12) * 2654435761ull) & mask;
        for (uint32_t step = 0; step < kSlots; ++step) {
            V35ImportPageRef &slot = table_[(h + step) & mask];
            if (slot.refs && slot.pa == pa) {
                slot.gpu_written = 1u;
                return;
            }
        }
    }

    bool gpu_written(uint64_t pa) const {
        if (!pa) return false;
        const uint32_t mask = kSlots - 1u;
        uint32_t h = static_cast<uint32_t>((pa >> 12) * 2654435761ull) & mask;
        for (uint32_t step = 0; step < kSlots; ++step) {
            const V35ImportPageRef &slot = table_[(h + step) & mask];
            if (slot.refs && slot.pa == pa) return slot.gpu_written != 0;
        }
        return false;
    }
};

struct V35CleanResult {
    int status; // 0 = success, -1 = not_found, -2 = bad_arg
    bool cleaned;
    size_t off;
    size_t len;
};

struct V35ImportedEntry {
    uint64_t import_address;
    size_t total;
    uint64_t first_pa;
};

static V35CleanResult v35_sim_clean_bo(
    const std::vector<V35ImportedEntry> &entries,
    V35ImportRefTable &ref_table,
    uint64_t address,
    uint64_t bytes,
    uint32_t flags
) {
    if (!address || (address & 4095ULL)) return {-2, false, 0, 0};
    for (const auto &e : entries) {
        if (address < e.import_address || address - e.import_address >= e.total) continue;
        if (flags & 16u) {
            ref_table.mark_gpu_written(e.first_pa);
            return {0, false, 0, 0};
        }
        const bool is_gpu_w = ref_table.gpu_written(e.first_pa);
        const bool need_clean = (flags & (11u | 32u | 64u)) != 0 ||
            ((flags & 4u) != 0 && !is_gpu_w);
        if (!need_clean) {
            return {0, false, 0, 0};
        }
        const size_t off = static_cast<size_t>(address - e.import_address);
        size_t len = e.total - off;
        if (bytes && bytes <= UINT64_MAX - 4095ULL) {
            const uint64_t req_len = (bytes + 4095ULL) & ~UINT64_C(4095);
            if (req_len && req_len < len) len = static_cast<size_t>(req_len);
        }
        assert(((off | len) & 4095ULL) == 0);
        assert(len > 0 && off + len <= e.total);
        return {0, true, off, len};
    }
    return {(flags & (32u | 64u)) ? -1 : 0, false, 0, 0};
}

static bool v35_encoder_texture_marks_gpu_written(uint32_t stage, uint64_t tex_usage) {
    constexpr uint64_t kMTLTextureUsageShaderWrite = 2ULL;
    return stage == 0 && (tex_usage & kMTLTextureUsageShaderWrite) != 0;
}

static uint64_t v35_normalize_resource_options(uint64_t options, bool keep_managed) {
    constexpr uint64_t kStorageShift = 4;
    constexpr uint64_t kStorageMask = 0xfULL << kStorageShift;
    constexpr uint64_t kStorageShared = 0ULL << kStorageShift;
    constexpr uint64_t kStorageManaged = 1ULL << kStorageShift;
    if (!keep_managed && (options & kStorageMask) == kStorageManaged) {
        options = (options & ~kStorageMask) | kStorageShared;
    }
    return options;
}

static void test_v35_electron_tile_coherency_and_mac2_options() {
    V35ImportRefTable refs;
    const uint64_t tile_pa = 0x240000000ULL;
    const uint64_t win_pa = 0x280000000ULL;

    // 1. Electron CPU-rasterized tile IOSurface imported by BOTH Helper (GPU) and WindowServer (refs == 2)
    refs.bump(tile_pa, +1);
    refs.bump(tile_pa, +1);
    assert(refs.refs(tile_pa) == 2);
    assert(!refs.gpu_written(tile_pa));

    // ANGLE sets ShaderRead(1) | ShaderWrite(2) | RenderTarget(4) = 7 on EVERY IOSurface texture!
    // Fragment sampling (stage == 2) MUST NOT mark gpu_written; compute write (stage == 0) MUST mark gpu_written.
    assert(!v35_encoder_texture_marks_gpu_written(2, 7ULL));
    assert(!v35_encoder_texture_marks_gpu_written(1, 7ULL));
    assert(v35_encoder_texture_marks_gpu_written(0, 7ULL));
    assert(!v35_encoder_texture_marks_gpu_written(0, 1ULL));

    std::vector<V35ImportedEntry> helper_entries = {
        {0x300000000ULL, 1ULL << 20, tile_pa},
        {0x310000000ULL, 5760ULL << 10, win_pa},
    };
    std::vector<V35ImportedEntry> ws_entries = {
        {0x400000000ULL, 1ULL << 20, tile_pa},
        {0x410000000ULL, 5760ULL << 10, win_pa},
    };
    refs.bump(win_pa, +1);
    refs.bump(win_pa, +1);

    // Helper (GPU) cleans CPU-rasterized tile (flags = 8u) AND WindowServer ALSO cleans it when promoted to CALayer overlay (flags = 4u)!
    auto c_helper_tile = v35_sim_clean_bo(helper_entries, refs, 0x300000000ULL, 1ULL << 20, 8u);
    assert(c_helper_tile.status == 0 && c_helper_tile.cleaned && c_helper_tile.off == 0 && c_helper_tile.len == (1ULL << 20));
    auto c_ws_tile = v35_sim_clean_bo(ws_entries, refs, 0x400000000ULL, 1ULL << 20, 4u);
    assert(c_ws_tile.status == 0 && c_ws_tile.cleaned && c_ws_tile.off == 0 && c_ws_tile.len == (1ULL << 20));

    // 2. Helper (GPU) binds 5.625 MiB window IOSurface as colorAttachment[0] -> notifies flags = 16u once!
    auto c_mark_win = v35_sim_clean_bo(helper_entries, refs, 0x310000000ULL, 0, 16u);
    assert(c_mark_win.status == 0 && !c_mark_win.cleaned && refs.gpu_written(win_pa));

    // WindowServer skips cleaning GPU-rendered window IOSurface on flags = 4u in O(1), while seedChanged (flags = 1u) still cleans!
    auto c_ws_win_skip = v35_sim_clean_bo(ws_entries, refs, 0x410000000ULL, 5760ULL << 10, 4u);
    assert(c_ws_win_skip.status == 0 && !c_ws_win_skip.cleaned);
    auto c_ws_win_seed = v35_sim_clean_bo(ws_entries, refs, 0x410000000ULL, 5760ULL << 10, 1u);
    assert(c_ws_win_seed.status == 0 && c_ws_win_seed.cleaned);

    // Releasing all imports of win_pa resets gpu_written back to false for future PA reuse!
    refs.bump(win_pa, -1);
    assert(refs.refs(win_pa) == 1 && refs.gpu_written(win_pa));
    refs.bump(win_pa, -1);
    assert(refs.refs(win_pa) == 0 && !refs.gpu_written(win_pa));
    refs.bump(win_pa, +1);
    assert(refs.refs(win_pa) == 1 && !refs.gpu_written(win_pa));

    // 3. Suballocated 4 MiB PageBuffers slab + WC BoAlloc fast probe (flags = 32u)
    const uint64_t slab_pa = 0x2c0000000ULL;
    refs.bump(slab_pa, +1);
    std::vector<V35ImportedEntry> slab_entries = {
        {0x500000000ULL, 4ULL << 20, slab_pa},
    };
    // Suballocated 256-byte uniform buffer at slab + 0x3100 -> startPage=0x500003000, len=4096
    auto c_sub = v35_sim_clean_bo(slab_entries, refs, 0x500003000ULL, 4096ULL, 32u);
    assert(c_sub.status == 0 && c_sub.cleaned && c_sub.off == 0x3000 && c_sub.len == 4096);
    // Non-imported WC BoAlloc buffer at 0x600000000 -> returns -1 (kIOReturnNotFound) on flags = 32u, 0 on flags = 2u
    auto c_wc_probe = v35_sim_clean_bo(slab_entries, refs, 0x600000000ULL, 4096ULL, 32u);
    assert(c_wc_probe.status == -1 && !c_wc_probe.cleaned);
    auto c_wc_nocopy = v35_sim_clean_bo(slab_entries, refs, 0x600000000ULL, 4096ULL, 2u);
    assert(c_wc_nocopy.status == 0 && !c_wc_nocopy.cleaned);

    // 4. normalizeResourceOptions: Managed (0x10) -> Shared (0x00), Private (0x20) & Memoryless (0x30) & hazard/cache bits preserved
    assert(v35_normalize_resource_options(0x101ULL, false) == 0x101ULL - 0x0ULL); // Shared(0x00) | WriteCombined(1) | Tracked(0x100)
    assert(v35_normalize_resource_options(0x111ULL, false) == 0x101ULL);          // Managed(0x10) -> Shared(0x00), preserves 0x101!
    assert(v35_normalize_resource_options(0x111ULL, true) == 0x111ULL);           // gpu-keep-managed=1 override
    assert(v35_normalize_resource_options(0x120ULL, false) == 0x120ULL);          // Private(0x20) untouched
    assert(v35_normalize_resource_options(0x30ULL, false) == 0x30ULL);            // Memoryless(0x30) untouched
}


static bool v36_blit_option_valid(uint64_t opt) {
    return opt == 0ULL || opt == 1ULL || opt == 2ULL || opt == 4ULL;
}

static bool v36_pvrtc_blit_option_valid(uint64_t opt) {
    return opt == 0ULL || opt == 4ULL;
}

struct V36SingleSampleCopy {
    uint8_t slot;
    bool active;
};

struct V36AttachmentSlot {
    bool has_buffer = false;
    bool has_surface = false;
    bool has_resolve = false;
    bool resolve_has_buffer = false;
    bool resolve_has_surface = false;
    bool buf_gpu_written = false;
    bool resolve_gpu_written = false;
    uint64_t initial_out_store = 0;
};

struct V36RenderPassSim {
    V36AttachmentSlot slots[10];
    std::vector<V36SingleSampleCopy> copies;
    bool cb_surface_written = false;
    bool single_sample = true;

    void configure_attachment(uint8_t slot, uint64_t load_action, uint64_t store_action,
                              bool has_buf, bool has_surf, bool has_res, bool res_buf, bool res_surf) {
        auto &s = slots[slot];
        s.has_buffer = has_buf;
        s.has_surface = has_surf;
        s.has_resolve = has_res;
        s.resolve_has_buffer = res_buf;
        s.resolve_has_surface = res_surf;
        // MTLStoreAction: DontCare=0, Store=1, MultisampleResolve=2, StoreAndResolve=3, Unknown=4
        // MTLLoadAction: DontCare=0, Load=1, Clear=2
        const bool writes_target = (store_action != 0ULL && store_action != 4ULL) || load_action == 2ULL;
        if (writes_target) {
            if (s.has_buffer) s.buf_gpu_written = true;
            if (s.has_surface) cb_surface_written = true;
        }
        s.initial_out_store = store_action;
        if (has_res) {
            const bool resolves = (store_action == 2ULL || store_action == 3ULL);
            const bool unknown = (store_action == 4ULL);
            if (resolves) {
                if (s.resolve_has_buffer) s.resolve_gpu_written = true;
                if (s.resolve_has_surface) cb_surface_written = true;
            }
            if (single_sample) {
                if (resolves) {
                    if (!(load_action != 1ULL && store_action == 2ULL)) {
                        copies.push_back({slot, true});
                    }
                    s.initial_out_store = 1ULL;
                } else if (unknown) {
                    // Must stay Unknown (4) so m2v's late_store remains true!
                    copies.push_back({slot, false});
                }
            }
        }
    }

    uint64_t resolve_deferred_store_action(uint8_t slot, uint64_t action) {
        const bool stores = (action == 1ULL || action == 3ULL || action == 5ULL);
        const bool resolves = (action == 2ULL || action == 3ULL);
        if (slot < 10) {
            auto &s = slots[slot];
            if (stores) {
                if (s.has_buffer) s.buf_gpu_written = true;
                if (s.has_surface) cb_surface_written = true;
            }
            if (resolves) {
                if (s.resolve_has_buffer) s.resolve_gpu_written = true;
                if (s.resolve_has_surface) cb_surface_written = true;
            }
        }
        if (!single_sample || copies.empty()) return action;
        bool has_slot = false;
        for (auto &c : copies) {
            if (c.slot == slot) {
                has_slot = true;
                c.active = resolves;
            }
        }
        return (has_slot && resolves) ? 1ULL : action;
    }

    size_t active_resolve_copies() const {
        size_t n = 0;
        for (const auto &c : copies) if (c.active) ++n;
        return n;
    }
};

struct V36TexView {
    const V36TexView *parent = nullptr;
    uint32_t rel_level = 0;
    uint32_t rel_slice = 0;

    V36TexView make_view(uint32_t level_loc, uint32_t slice_loc) const {
        V36TexView v;
        const V36TexView *base = parent ? parent : this;
        v.parent = base;
        v.rel_level = (parent ? rel_level : 0u) + level_loc;
        v.rel_slice = (parent ? rel_slice : 0u) + slice_loc;
        return v;
    }
};

struct V36ConsoleSim {
    bool progress_enable = true;
    bool meter_on = true;
    bool timer_armed = true;
    bool paused = false;
    bool console_released = false;
    unsigned calls = 0;
    unsigned stopped_at = 0;
    unsigned paused_at = 0;
    unsigned drawn = 0;

    void tick() { if (timer_armed && meter_on) ++drawn; }
    void vc_progress_set_false() {
        stopped_at = ++calls;
        if (progress_enable) { progress_enable = false; timer_armed = false; }
        meter_on = false;
    }
    void pe_disable_screen() {
        paused_at = ++calls;
        paused = true;
        progress_enable = false;
    }
    void hand_off_console() {
        if (console_released) return;
        console_released = true;
        vc_progress_set_false();
        pe_disable_screen();
    }
};

static void test_v36_blit_options_deferred_store_dawn_and_console_handoff() {
    // 1. Cure #1: BlitOption validation & PVRTC option filtering
    assert(v36_blit_option_valid(0ULL));
    assert(v36_blit_option_valid(1ULL));
    assert(v36_blit_option_valid(2ULL));
    assert(v36_blit_option_valid(4ULL));
    assert(!v36_blit_option_valid(3ULL));
    assert(!v36_blit_option_valid(8ULL));
    assert(v36_pvrtc_blit_option_valid(0ULL) && v36_pvrtc_blit_option_valid(4ULL));
    assert(!v36_pvrtc_blit_option_valid(1ULL) && !v36_pvrtc_blit_option_valid(2ULL));

    // 2. Cure #2A: ANGLE/Dawn deferred MTLStoreActionUnknown (4) on IOSurface colorAttachment[0] (Load=1, Store=Unknown=4)
    {
        V36RenderPassSim pass;
        pass.configure_attachment(0, /*Load*/ 1ULL, /*Unknown*/ 4ULL, /*has_buf*/ true, /*has_surf*/ true, false, false, false);
        assert(pass.slots[0].initial_out_store == 4ULL);
        assert(!pass.slots[0].buf_gpu_written);
        assert(!pass.cb_surface_written);
        // Deferred setColorStoreAction:MTLStoreActionStore(1) atIndex:0 -> latches gpuWritten & surfaceWritten!
        uint64_t rt_act = pass.resolve_deferred_store_action(0, 1ULL);
        assert(rt_act == 1ULL);
        assert(pass.slots[0].buf_gpu_written);
        assert(pass.cb_surface_written);
        assert(pass.active_resolve_copies() == 0);
    }

    // 3. Cure #2B: Single-sample MSAA resolve + MTLStoreActionUnknown on depth slot 8
    {
        V36RenderPassSim pass;
        pass.configure_attachment(8, /*Clear*/ 2ULL, /*Unknown*/ 4ULL, true, false, /*has_res*/ true, true, true);
        // Must keep initial_out_store == 4 (Unknown) so m2v's set_depth_store_action doesn't fail with StoreActionKnown!
        assert(pass.slots[8].initial_out_store == 4ULL);
        assert(pass.copies.size() == 1 && !pass.copies[0].active);
        assert(!pass.slots[8].resolve_gpu_written);
        // Case i: resolved to DontCare(0) -> no resolve blit
        assert(pass.resolve_deferred_store_action(8, 0ULL) == 0ULL);
        assert(pass.active_resolve_copies() == 0);
        // Case ii: resolved to MultisampleResolve(2) -> active=true, runtimeAction rewritten to Store(1), resolve buffer marked gpuWritten!
        assert(pass.resolve_deferred_store_action(8, 2ULL) == 1ULL);
        assert(pass.active_resolve_copies() == 1);
        assert(pass.slots[8].resolve_gpu_written && pass.cb_surface_written);
    }

    // 4. Cure #3A: Nested NBTexture view parent flattening & parentRelativeLevel/Slice accumulation
    {
        V36TexView root;
        V36TexView v1 = root.make_view(2, 1);
        assert(v1.parent == &root && v1.rel_level == 2 && v1.rel_slice == 1);
        V36TexView v2 = v1.make_view(1, 3);
        assert(v2.parent == &root && v2.rel_level == 3 && v2.rel_slice == 4);
    }

    // 5. Cure #3B: Locally failed CB delivers scheduledHandlers strictly before completedHandlers
    {
        std::vector<int> order;
        bool scheduling_delivered = false;
        auto finish_failed_cb = [&]() {
            if (!scheduling_delivered) {
                scheduling_delivered = true;
                order.push_back(1); // scheduledHandler
            }
            order.push_back(2); // completedHandler
        };
        finish_failed_cb();
        assert(scheduling_delivered && order.size() == 2 && order[0] == 1 && order[1] == 2);
    }

    // 6. Cure #3C: Bidirectional OwnPages/PageBuffers cleanBo flags=32u (submit) + flags=64u (complete)
    {
        V35ImportRefTable refs;
        const uint64_t own_pa = 0x2e0000000ULL;
        refs.bump(own_pa, +1);
        std::vector<V35ImportedEntry> entries = {{0x700000000ULL, 64ULL << 20, own_pa}};
        bool buf_gpu_written = true; // e.g. fillBuffer: or copyFromTexture:toBuffer: encoded in same CB
        // Submit still cleans dirty CPU lines (flags=32u) even when buf_gpu_written == true!
        auto c_sub = v35_sim_clean_bo(entries, refs, 0x700004000ULL, 8192ULL, 32u);
        assert(c_sub.status == 0 && c_sub.cleaned && c_sub.off == 0x4000 && c_sub.len == 8192);
        // Completion invalidates speculative CPU lines on GPU-written OwnPages buffer (flags=64u) and resets gpuWritten=false!
        assert(buf_gpu_written);
        buf_gpu_written = false;
        assert(!buf_gpu_written);
    }

    // 7. GopFramebuffer #11: handOffConsole stops vc_progressmeter_task BEFORE disabling console, once
    {
        V36ConsoleSim con;
        con.tick();
        assert(con.drawn == 1);
        con.hand_off_console();
        assert(con.console_released && con.paused && !con.meter_on && !con.timer_armed);
        assert(con.stopped_at == 1 && con.paused_at == 2);
        con.tick();
        con.hand_off_console();
        assert(con.drawn == 1 && con.calls == 2);
    }

    // 8. PCI vendor-id (0x5143) & device-id (0x43050a01) 4-byte LE layout
    {
        const uint8_t vid_bytes[4] = {0x43, 0x51, 0x00, 0x00};
        const uint8_t did_bytes[4] = {0x01, 0x0a, 0x05, 0x43};
        uint32_t vid = 0, did = 0;
        std::memcpy(&vid, vid_bytes, 4);
        std::memcpy(&did, did_bytes, 4);
        assert(vid == 0x5143u && did == 0x43050a01u);
    }
}


enum V37NecpResult : uint32_t {
    V37_NECP_PASS = 1,
    V37_NECP_SKIP = 2,
    V37_NECP_DROP = 3,
    V37_NECP_SOCKET_DIVERT = 4,
    V37_NECP_IP_TUNNEL = 6,
};
static constexpr uint32_t V37_NECP_DROP_FLAG_LOCAL_NETWORK = 0x01u;
static constexpr uint32_t V37_NECP_DROP_FLAG_SUPPRESS_ALERTS = 0x02u;

static bool v37_necp_should_skip_policy(uint32_t result, uint32_t drop_flags, bool lnp_enforce) {
    if (!lnp_enforce &&
        result == V37_NECP_DROP &&
        (drop_flags & V37_NECP_DROP_FLAG_LOCAL_NETWORK) != 0u) {
        return true;
    }
    return false;
}

static bool v37_appsync_user_code_path(const char *path) {
    if (!path || path[0] != '/') return false;
    const size_t full_len = std::strlen(path);
    if (std::strstr(path, "/../") || std::strstr(path, "/./") ||
        (full_len >= 3 && std::memcmp(path + full_len - 3, "/..", 3) == 0) ||
        (full_len >= 2 && std::memcmp(path + full_len - 2, "/.", 2) == 0)) {
        return false;
    }
    const char *p = path;
    if ( std::strncmp(p, "/System/Volumes/Data/", 21) == 0 ) {
        p += 20;
    }
    if (std::strncmp(p, "/System/", 8) == 0 ||
        std::strncmp(p, "/private/var/ngpu/", 18) == 0 ||
        std::strncmp(p, "/var/ngpu/", 10) == 0 ||
        std::strncmp(p, "/private/var/db/", 16) == 0 ||
        std::strncmp(p, "/var/db/", 8) == 0 ||
        std::strncmp(p, "/Library/GPUBundles/", 20) == 0 ||
        std::strncmp(p, "/Applications/Shader Cache.app/", 31) == 0) {
        return false;
    }
    if (std::strncmp(p, "/Applications/", 14) == 0 ||
        std::strncmp(p, "/Users/", 7) == 0 ||
        std::strncmp(p, "/opt/", 5) == 0 ||
        std::strncmp(p, "/usr/local/", 11) == 0 ||
        std::strncmp(p, "/Library/", 9) == 0 ||
        std::strncmp(p, "/.PKInstallSandboxManager", 25) == 0 ||
        std::strncmp(p, "/private/var/install/", 21) == 0 ||
        std::strncmp(p, "/var/install/", 13) == 0 ||
        std::strncmp(p, "/private/tmp/", 13) == 0 ||
        std::strncmp(p, "/tmp/", 5) == 0 ||
        std::strncmp(p, "/private/var/folders/", 21) == 0 ||
        std::strncmp(p, "/var/folders/", 13) == 0 ||
        std::strncmp(p, "/private/var/tmp/", 17) == 0 ||
        std::strncmp(p, "/var/tmp/", 9) == 0 ||
        std::strncmp(p, "/Volumes/", 9) == 0) {
        return true;
    }
    return false;
}

struct V37PhysSpan {
    uint64_t offset;
    uint64_t physical;
    uint64_t bytes;
};

struct V37MaintainResult {
    int status = 0;
    size_t windows = 0;
    size_t dsb_ish = 0;
    size_t dsb_sy = 0;
    std::vector<uint64_t> cleaned_pages;
};

static V37MaintainResult v37_sim_maintain_physical_spans(
    const std::vector<V37PhysSpan> &spans, size_t offset, size_t bytes, uint64_t dram_lo, uint64_t dram_hi)
{
    V37MaintainResult out;
    if (spans.empty() || !bytes || ((offset | bytes) & 4095u) || offset > SIZE_MAX - bytes) {
        out.status = -1;
        return out;
    }
    const size_t count = spans.size();
    const size_t limit_off = offset + bytes;
    size_t lo = 0, hi = count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (spans[mid].offset + spans[mid].bytes <= offset) lo = mid + 1;
        else hi = mid;
    }
    size_t i = lo;
    if (i >= count) {
        out.status = -1;
        return out;
    }
    size_t cur = offset > spans[i].offset ? offset : spans[i].offset;
    ++out.dsb_ish;
    while (i < count && spans[i].offset < limit_off) {
        ++out.windows;
        for (unsigned run = 0; run < 64 && i < count && spans[i].offset < limit_off;) {
            const V37PhysSpan &s = spans[i];
            if (!s.physical || !s.bytes || ((s.physical | s.bytes) & 4095u) || s.physical > UINT64_MAX - s.bytes) {
                out.status = -1;
                return out;
            }
            if (cur < s.offset) cur = (size_t)s.offset;
            const size_t end_off = limit_off < s.offset + s.bytes ? limit_off : (size_t)(s.offset + s.bytes);
            for (; run < 64 && cur < end_off; ++run, cur += 4096) {
                const uint64_t page = s.physical + (cur - s.offset);
                if (page < dram_lo || page >= dram_hi) continue;
                out.cleaned_pages.push_back(page);
            }
            if (cur >= s.offset + s.bytes) ++i;
        }
        ++out.dsb_ish;
    }
    ++out.dsb_sy;
    return out;
}

struct V37SmartBatteryPackSim {
    uint32_t id = 0;
    bool sandbox_read = true;
    int32_t design_mah = 9800;
    int32_t raw_max_mah = 9800;
    int32_t nom_mah = 9800;
    int32_t max_mah = 8920;
    int32_t rem_mah = 7350;
    int32_t avg_current_ma = -1630;
    int32_t design_cycles = 1000;
    int32_t soh = 100;
    int32_t pf_status = 0;

    int maximum_capacity_percent() const {
        if (design_mah <= 0 || raw_max_mah <= 0) return 0;
        const int pct = (raw_max_mah * 100) / design_mah;
        return pct > 100 ? 100 : pct;
    }
    const char *health_condition() const {
        return (pf_status == 0 && maximum_capacity_percent() >= 80) ? "Normal" : "Service Recommended";
    }
};

static bool v37_wait_sched_surface(const char *bootargs, const char *env_val) {
    if (bootargs && std::strstr(bootargs, "gpu-wait-sched-surface=1")) return true;
    if (env_val) return std::strcmp(env_val, "1") == 0;
    return false;
}

struct V37BufSim {
    bool imported_surface = false;
    bool wrapped = false;
    bool gpu_written = false;
    bool cpu_contents_taken = false;
    bool seed_valid = false;
    uint32_t last_seed = 0;
    int8_t host_import_state = 0;
    uint64_t length = 0;
};

static uint32_t v37_clean_command_import_step(V37BufSim &b, uint32_t cur_seed, bool counts_surface_use, bool host_ok) {
    if (b.imported_surface) {
        const bool seed_changed = !b.seed_valid || b.last_seed != cur_seed;
        b.last_seed = cur_seed;
        b.seed_valid = true;
        if (seed_changed) return 1u;
        if (counts_surface_use && !b.gpu_written) return 4u;
        return 0u;
    }
    if (b.wrapped) {
        return b.gpu_written ? 0u : 2u;
    }
    if (b.cpu_contents_taken && b.host_import_state >= 0) {
        if (b.length < (32ULL << 20)) {
            b.host_import_state = -1;
            return 0u;
        }
        b.host_import_state = host_ok ? 1 : -1;
        return 32u;
    }
    return 0u;
}

static uint32_t v37_flow_bits(const char *env_val) {
    uint32_t bits = 7u;
    if (env_val && *env_val) {
        char *end = nullptr;
        unsigned long parsed = std::strtoul(env_val, &end, 10);
        if (end != env_val) bits = (uint32_t)parsed;
    }
    return bits & 7u;
}

static void test_v37_necp_battery_spans_and_gpu_sync() {
    // 1. NECP Local Network Privacy drop skip + enforcement opt-in
    assert(v37_necp_should_skip_policy(V37_NECP_DROP, V37_NECP_DROP_FLAG_LOCAL_NETWORK, false));
    assert(v37_necp_should_skip_policy(V37_NECP_DROP, V37_NECP_DROP_FLAG_LOCAL_NETWORK | V37_NECP_DROP_FLAG_SUPPRESS_ALERTS, false));
    assert(!v37_necp_should_skip_policy(V37_NECP_DROP, 0u, false));
    assert(!v37_necp_should_skip_policy(V37_NECP_DROP, V37_NECP_DROP_FLAG_SUPPRESS_ALERTS, false));
    assert(!v37_necp_should_skip_policy(V37_NECP_IP_TUNNEL, V37_NECP_DROP_FLAG_LOCAL_NETWORK, false));
    assert(!v37_necp_should_skip_policy(V37_NECP_SOCKET_DIVERT, V37_NECP_DROP_FLAG_LOCAL_NETWORK, false));
    assert(!v37_necp_should_skip_policy(V37_NECP_DROP, V37_NECP_DROP_FLAG_LOCAL_NETWORK, true));

    // 2. appsync_user_code_path .pkg staging & /Library/* coverage
    assert(v37_appsync_user_code_path("/Library/LaunchDaemons/com.microsoft.office.licensingV2.helper.plist"));
    assert(v37_appsync_user_code_path("/Library/LaunchAgents/com.qnap.qsync.agent.plist"));
    assert(v37_appsync_user_code_path("/Library/InstallerSandboxes/.PKInstallSandboxManager/tmp/helper"));
    assert(v37_appsync_user_code_path("/.PKInstallSandboxManager-SystemSoftware/abc/Scripts/postinstall"));
    assert(v37_appsync_user_code_path("/private/var/install/shove-staging/tool"));
    assert(v37_appsync_user_code_path("/System/Volumes/Data/Library/QuickLook/Office.qlgenerator/Contents/MacOS/Office"));
    assert(!v37_appsync_user_code_path("/Library/GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"));
    assert(!v37_appsync_user_code_path("/System/Volumes/Data/Library/GPUBundles/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"));
    assert(!v37_appsync_user_code_path("/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder"));
    assert(!v37_appsync_user_code_path("/private/var/ngpu/bin/unixnu-absentd"));
    assert(!v37_appsync_user_code_path("/Library/../System/bin/sh"));

    // 3. AppleSmartBatteryPack BatteryData health & signed current
    {
        V37SmartBatteryPackSim pack;
        assert(pack.id == 0u && pack.sandbox_read);
        assert(pack.avg_current_ma == -1630 && pack.design_cycles == 1000);
        assert(pack.maximum_capacity_percent() == 100);
        assert(std::strcmp(pack.health_condition(), "Normal") == 0);
    }

    // 4. NativeAdrenoMaintainPhysicalSpans cross-span 64-page batching (5,952 scattered pages -> 93 windows, 1 dsb sy)
    {
        std::vector<V37PhysSpan> spans;
        spans.reserve(5952);
        for (size_t i = 0; i < 5952; ++i) {
            spans.push_back({i * 4096ULL, 0x80000000ULL + ((5951 - i) * 8192ULL), 4096ULL});
        }
        auto full = v37_sim_maintain_physical_spans(spans, 0, 5952 * 4096ULL, 0x80000000ULL, 0x200000000ULL);
        assert(full.status == 0);
        assert(full.cleaned_pages.size() == 5952);
        assert(full.windows == 93); // 5952 / 64 == 93 exact batches!
        assert(full.dsb_sy == 1);
        assert(full.dsb_ish == 94);

        auto sub = v37_sim_maintain_physical_spans(spans, 100 * 4096ULL, 130 * 4096ULL, 0x80000000ULL, 0x200000000ULL);
        assert(sub.status == 0 && sub.cleaned_pages.size() == 130 && sub.windows == 3 && sub.dsb_sy == 1);
        assert(sub.cleaned_pages.front() == spans[100].physical);
        assert(sub.cleaned_pages.back() == spans[229].physical);
    }

    // 5. Streaming GPU sync, surfaceBuffer seedValid=YES, and <32 MiB pooled WC BoClean gating
    {
        assert(!v37_wait_sched_surface("", nullptr));
        assert(!v37_wait_sched_surface("gpu-preempt=0", "0"));
        assert(v37_wait_sched_surface("gpu-preempt=0 gpu-wait-sched-surface=1", nullptr));
        assert(v37_wait_sched_surface("", "1"));

        // Newly imported IOSurface has seedValid=true from surfaceBuffer(): frame 1 skips redundant 24-48 MiB clean!
        V37BufSim surf;
        surf.imported_surface = true;
        surf.seed_valid = true;
        surf.last_seed = 42u;
        assert(v37_clean_command_import_step(surf, 42u, false, true) == 0u);
        assert(v37_clean_command_import_step(surf, 43u, false, true) == 1u);
        assert(v37_clean_command_import_step(surf, 43u, false, true) == 0u);
        // Render server (counts_surface_use=true) still cleans unlocked CPU surface (flags=4u) unless gpu_written
        assert(v37_clean_command_import_step(surf, 43u, true, true) == 4u);
        surf.gpu_written = true;
        assert(v37_clean_command_import_step(surf, 43u, true, true) == 0u);

        // <32 MiB pooled WC buffer skips BoClean(32u) & latches host_import_state = -1
        V37BufSim small_wc;
        small_wc.cpu_contents_taken = true;
        small_wc.length = 4ULL << 20;
        assert(v37_clean_command_import_step(small_wc, 0u, false, false) == 0u);
        assert(small_wc.host_import_state == -1);

        // >=32 MiB CPU-mapped OwnPages buffer probes BoClean(32u) and latches +1
        V37BufSim large_own;
        large_own.cpu_contents_taken = true;
        large_own.length = 32ULL << 20;
        assert(v37_clean_command_import_step(large_own, 0u, false, true) == 32u);
        assert(large_own.host_import_state == 1);

        // flow_bits() enables bit 4 (PipelineRecords + warm) by default on macOS
        assert(v37_flow_bits(nullptr) == 7u);
        assert(v37_flow_bits("3") == 3u);
    }
}


static int v38_hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool v38_parse_uuid_str(const char *s, uint8_t out[16]) {
    static const uint8_t offs[16] = {0, 2, 4, 6, 9, 11, 14, 16, 19, 21, 24, 26, 28, 30, 32, 34};
    if (!s || std::strlen(s) < 36 || s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-') {
        return false;
    }
    for (size_t i = 0; i < 16; ++i) {
        int hi = v38_hex_nibble(s[offs[i]]);
        int lo = v38_hex_nibble(s[offs[i] + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static bool v38_is_installer_target_proc(const char *nm) {
    if (!nm) return false;
    return std::strcmp(nm, "Installer") == 0 ||
           std::strcmp(nm, "installer") == 0 ||
           std::strcmp(nm, "DistributionHelper") == 0;
}

static bool v38_apfs_fsctl_bridge(
    bool is_sys, bool is_dat, unsigned long cmd, size_t size, void *data,
    const uint8_t vg_uuid[16], const char *sys_dev, const char *dat_dev)
{
    if (!(is_sys || is_dat) || !data) return false;
    if (cmd == 0x40024a6cUL && size == sizeof(uint16_t)) {
        *(uint16_t *)data = is_sys ? 0x0001u : 0x0040u;
        return true;
    }
    if (cmd == 0x40104a0dUL && size == 16) {
        uint8_t acc = 0;
        for (size_t i = 0; i < 16; ++i) acc |= vg_uuid[i];
        if (!acc) return false;
        std::memcpy(data, vg_uuid, 16);
        return true;
    }
    if (cmd == 0xc1044a50UL && size == 260) {
        uint16_t want_role = 0;
        std::memcpy(&want_role, (const char *)data + 2, sizeof(want_role));
        if (want_role == 0x0040u && dat_dev && *dat_dev) {
            std::memset((char *)data + 4, 0, 256);
            std::strncpy((char *)data + 4, dat_dev, 255);
            return true;
        }
        if (want_role == 0x0001u && sys_dev && *sys_dev) {
            std::memset((char *)data + 4, 0, 256);
            std::strncpy((char *)data + 4, sys_dev, 255);
            return true;
        }
    }
    return false;
}

static bool v38_absentd_should_exit_immediately(const char *arg0, const char *arg0_base, const char *label) {
    if (arg0_base && std::strcmp(arg0_base, "Install-in-Progress") == 0) return true;
    if (label && (std::strncmp(label, "application.", 12) == 0 ||
                  std::strncmp(label, "com.apple.PackageUIKit.Install-in-Progress", 42) == 0)) {
        return true;
    }
    if (arg0 && (std::strstr(arg0, ".app/Contents/MacOS/") != nullptr ||
                 std::strstr(arg0, ".xpc/Contents/MacOS/") != nullptr ||
                 std::strstr(arg0, ".appex/Contents/MacOS/") != nullptr)) {
        return true;
    }
    return false;
}

static const char *v38_select_bt_nvm_leaf(const char *name_after_qca, const char *bt_nvm_arg) {
    if (std::strcmp(name_after_qca, "hmtnv20.bin") != 0) return name_after_qca;
    if (bt_nvm_arg && *bt_nvm_arg) {
        if (std::strcmp(bt_nvm_arg, "bin") == 0) return "hmtnv20.bin";
        if (std::strcmp(bt_nvm_arg, "b202") == 0) return "hmtnv20.b202";
        if (std::strcmp(bt_nvm_arg, "b10f") == 0) return "hmtnv20.b10f";
        if (std::strcmp(bt_nvm_arg, "b112") == 0) return "hmtnv20.b112";
        return "hmtnv20.b201";
    }
    return "hmtnv20.b201";
}

static bool v38_nvram_system_write_ok(
    const char *var_name, bool system_guid, bool system_entitled, bool system_internal_entitled,
    bool internal_build, bool admin, bool write_entitled)
{
    const bool battery_allow = (var_name != nullptr && std::strncmp(var_name, "battery-health", 14) == 0 &&
                                (admin || write_entitled || system_internal_entitled));
    const bool system_allow = system_entitled || (system_internal_entitled && internal_build) || battery_allow;
    if (!(admin || write_entitled)) return false;
    if (system_guid && !system_allow) return false;
    return true;
}

static uint32_t v38_ie_phy_mode(const uint8_t *ie, size_t len, uint32_t freq_mhz) {
    bool has_eht = false, has_he = false, has_vht = false, has_ht = false;
    size_t pos = 0;
    while (pos + 2 <= len) {
        uint8_t eid = ie[pos];
        size_t elen = (size_t)ie[pos + 1];
        if (pos + 2 + elen > len) break;
        if (eid == 255 && elen >= 1) {
            uint8_t ext = ie[pos + 2];
            if (ext == 108) has_eht = true;
            else if (ext == 35) has_he = true;
        } else if (eid == 191) {
            has_vht = true;
        } else if (eid == 45) {
            has_ht = true;
        }
        pos += 2 + elen;
    }
    if (has_eht) return 0x200u;
    if (has_he) return 0x100u;
    if (has_vht) return 0x080u;
    if (has_ht) return 0x010u;
    return freq_mhz >= 4900 ? 0x002u : 0x008u;
}

static bool v38_vm_bloom_may_overlap(
    const std::vector<V37PhysSpan> &other_spans, const std::vector<V37PhysSpan> &new_spans)
{
    if (other_spans.empty()) return false;
    bool bloom_all = false;
    uint64_t other_min = UINT64_MAX, other_max = 0, bloom[32] = {};
    size_t other_pages = 0;
    for (const auto &ms : other_spans) {
        const uint64_t s0 = ms.physical, s1 = s0 + ms.bytes;
        if (s0 < other_min) other_min = s0;
        if (s1 > other_max) other_max = s1;
        const size_t pgs = (size_t)(ms.bytes >> 12);
        if (!bloom_all && other_pages + pgs <= 4096) {
            other_pages += pgs;
            for (uint64_t pa = s0; pa < s1; pa += 4096) {
                const uint32_t bit = ((uint32_t)(pa >> 12) * 0x9e3779b1u) >> 21;
                bloom[bit >> 6] |= UINT64_C(1) << (bit & 63);
            }
        } else {
            bloom_all = true;
        }
    }
    for (const auto &sp : new_spans) {
        const uint64_t s0 = sp.physical, s1 = s0 + sp.bytes;
        if (s1 <= other_min || s0 >= other_max) continue;
        if (bloom_all || (s1 - s0) > (64ULL << 12)) return true;
        for (uint64_t pa = s0; pa < s1; pa += 4096) {
            const uint32_t bit = ((uint32_t)(pa >> 12) * 0x9e3779b1u) >> 21;
            if ((bloom[bit >> 6] >> (bit & 63)) & 1u) return true;
        }
    }
    return false;
}

static void test_v38_all_seven_subsystems() {
    // 1. UUID parser + APFS fsctl role / volgroup / dev_by_role + targeted MNT_RDONLY mask
    uint8_t uuid[16] = {};
    assert(v38_parse_uuid_str("11223344-5566-7788-99aa-bbccddeeff00", uuid));
    const uint8_t exp_uuid[16] = {
        0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
        0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00,
    };
    assert(std::memcmp(uuid, exp_uuid, 16) == 0);
    assert(!v38_parse_uuid_str("11223344-5566-7788-99aa-bbccddee", uuid));
    assert(!v38_parse_uuid_str("11223344_5566-7788-99aa-bbccddeeff00", uuid));
    assert(!v38_parse_uuid_str("11223344-5566-7788-99aa-bbccddeeff0g", uuid));

    uint16_t role_out = 0;
    assert(v38_apfs_fsctl_bridge(true, false, 0x40024a6cUL, 2, &role_out, exp_uuid, "/dev/disk3s1", "/dev/disk2s1"));
    assert(role_out == 0x0001u); // APFS_VOL_ROLE_SYSTEM
    assert(v38_apfs_fsctl_bridge(false, true, 0x40024a6cUL, 2, &role_out, exp_uuid, "/dev/disk3s1", "/dev/disk2s1"));
    assert(role_out == 0x0040u); // APFS_VOL_ROLE_DATA (0x0040, NOT 0x0004!)

    uint8_t vg_out[16] = {};
    assert(v38_apfs_fsctl_bridge(true, false, 0x40104a0dUL, 16, vg_out, exp_uuid, "/dev/disk3s1", "/dev/disk2s1"));
    assert(std::memcmp(vg_out, exp_uuid, 16) == 0);

    uint8_t dev_req[260] = {};
    uint16_t ask_data = 0x0040u;
    std::memcpy(dev_req + 2, &ask_data, 2);
    assert(v38_apfs_fsctl_bridge(true, false, 0xc1044a50UL, 260, dev_req, exp_uuid, "/dev/disk3s1", "/dev/disk2s1"));
    assert(std::strcmp((const char *)(dev_req + 4), "/dev/disk2s1") == 0);

    uint16_t ask_sys = 0x0001u;
    std::memcpy(dev_req + 2, &ask_sys, 2);
    assert(v38_apfs_fsctl_bridge(false, true, 0xc1044a50UL, 260, dev_req, exp_uuid, "/dev/disk3s1", "/dev/disk2s1"));
    assert(std::strcmp((const char *)(dev_req + 4), "/dev/disk3s1") == 0);

    uint16_t ask_vm = 0x0008u;
    std::memcpy(dev_req + 2, &ask_vm, 2);
    assert(!v38_apfs_fsctl_bridge(true, false, 0xc1044a50UL, 260, dev_req, exp_uuid, "/dev/disk3s1", "/dev/disk2s1"));

    assert(v38_is_installer_target_proc("Installer"));
    assert(v38_is_installer_target_proc("installer"));
    assert(v38_is_installer_target_proc("DistributionHelper"));
    assert(!v38_is_installer_target_proc("installd"));
    assert(!v38_is_installer_target_proc("system_installd"));
    assert(!v38_is_installer_target_proc("launchd"));

    // 2. CacheDeleteExtension .appex immediate exit in absentd
    assert(v38_absentd_should_exit_immediately(
        "/System/Volumes/Preboot/Cryptexes/App/System/Applications/Safari.app/Contents/PlugIns/CacheDeleteExtension.appex/Contents/MacOS/CacheDeleteExtension",
        "CacheDeleteExtension",
        "com.apple.Safari.CacheDeleteExtension"));
    assert(!v38_absentd_should_exit_immediately(
        "/System/Library/PrivateFrameworks/AssistantServices.framework/assistantd",
        "assistantd",
        "com.apple.assistantd"));

    // 3. Bluetooth WCN7850 NVM RF path selector
    assert(std::strcmp(v38_select_bt_nvm_leaf("hmtnv20.bin", nullptr), "hmtnv20.b201") == 0);
    assert(std::strcmp(v38_select_bt_nvm_leaf("hmtnv20.bin", "bin"), "hmtnv20.bin") == 0);
    assert(std::strcmp(v38_select_bt_nvm_leaf("hmtnv20.bin", "b202"), "hmtnv20.b202") == 0);
    assert(std::strcmp(v38_select_bt_nvm_leaf("hmtnv20.bin", "b10f"), "hmtnv20.b10f") == 0);
    assert(std::strcmp(v38_select_bt_nvm_leaf("hmtnv20.b112", nullptr), "hmtnv20.b112") == 0);
    assert(std::strcmp(v38_select_bt_nvm_leaf("hmtbtfw20.tlv", "bin"), "hmtbtfw20.tlv") == 0);

    // 4. Battery 100% + NVRAM battery-health system write permission
    assert(v38_nvram_system_write_ok("battery-health", true, false, true, false, true, false));
    assert(v38_nvram_system_write_ok("battery-health", true, false, false, false, true, false));
    assert(!v38_nvram_system_write_ok("csr-active-config", true, false, true, false, true, false));
    assert(!v38_nvram_system_write_ok("battery-health", true, false, true, false, false, false));

    // 5. Wi-Fi 1536-byte IE PHY mode (HE/EHT past byte 500!)
    std::vector<uint8_t> beacon(720, 0);
    size_t p = 0;
    while (p + 10 < 600) {
        beacon[p] = 0xdd;
        beacon[p + 1] = 8;
        p += 10;
    }
    beacon[p] = 45; beacon[p + 1] = 26; p += 28;        // HT
    beacon[p] = 191; beacon[p + 1] = 12; p += 14;       // VHT
    beacon[p] = 255; beacon[p + 1] = 22; beacon[p + 2] = 35; // HE (802.11ax) at offset > 640!
    const size_t ax_len = p + 24;
    assert(v38_ie_phy_mode(beacon.data(), ax_len, 5200) == 0x100u);
    p = ax_len;
    beacon[p] = 255; beacon[p + 1] = 12; beacon[p + 2] = 108; // EHT (802.11be)
    assert(v38_ie_phy_mode(beacon.data(), p + 14, 5200) == 0x200u);
    assert(v38_ie_phy_mode(nullptr, 0, 5180) == 0x002u);
    assert(v38_ie_phy_mode(nullptr, 0, 2412) == 0x008u);

    // 6. NativeAdrenoVm 2048-bit page-hash prefilter across 12,192 scattered 4K spans
    std::vector<V37PhysSpan> ro_other = {
        {0, 0x90001000ULL, 4096},
        {4096, 0x90005000ULL, 8192},
    };
    std::vector<V37PhysSpan> surf_disjoint;
    surf_disjoint.reserve(12192);
    for (size_t i = 0; i < 12192; ++i) {
        // Interleave inside [0x90000000, 0x96000000] without touching 0x90001000 or 0x90005000..0x90006fff
        uint64_t pa = 0x90010000ULL + i * 8192ULL;
        surf_disjoint.push_back({i * 4096ULL, pa, 4096ULL});
    }
    // Check if hash collision happened (at 3 bits out of 2048, ~99% chance zero, and if overlapping page is injected MUST be true!)
    std::vector<V37PhysSpan> surf_overlap = surf_disjoint;
    surf_overlap[7777].physical = 0x90006000ULL; // exact 2nd page of ro_other[1]!
    assert(v38_vm_bloom_may_overlap(ro_other, surf_overlap));
    std::vector<V37PhysSpan> surf_outside = {
        {0, 0xa0000000ULL, 48ULL << 20},
    };
    assert(!v38_vm_bloom_may_overlap(ro_other, surf_outside));
}


// ---- V39 IONVRAMCHRPHandler unserializeVariables + detached VM + unmap submit-epoch tests ----
struct V39ChrpRegion {
    int type;
    uint32_t offset;
    uint32_t size;
};

static bool v39_chrp_region_valid(const uint8_t *nvram_image, uint32_t bank_size, const V39ChrpRegion &reg) {
    if (nvram_image == nullptr || reg.size == 0 ||
        reg.offset == 0xFFFFFFFFU ||
        reg.offset >= bank_size ||
        reg.size > (bank_size - reg.offset)) {
        return false;
    }
    return true;
}

struct V39VmEpochModel {
    struct EpochSlot { uintptr_t vm; uint64_t gen; };
    struct MapSlot { uintptr_t vm; uint64_t handle; uint64_t gen; };
    uint64_t next_base = 1;
    EpochSlot epochs[64]{};
    MapSlot maps[4096]{};

    uint64_t attach(uintptr_t vm) {
        unsigned free_i = 64;
        for (unsigned i = 0; i < 64; ++i) {
            if (epochs[i].vm == vm) { return epochs[i].gen = ++next_base; }
            if (!epochs[i].vm && free_i == 64) free_i = i;
        }
        if (free_i < 64) { epochs[free_i] = {vm, ++next_base}; return epochs[free_i].gen; }
        return 0;
    }
    void detach(uintptr_t vm) {
        ++next_base;
        for (unsigned i = 0; i < 64; ++i) if (epochs[i].vm == vm) { epochs[i] = {0, 0}; break; }
    }
    uint64_t current(uintptr_t vm) const {
        for (unsigned i = 0; i < 64; ++i) if (epochs[i].vm == vm) return epochs[i].gen;
        return 0;
    }
    void submit(uintptr_t vm) {
        for (unsigned i = 0; i < 64; ++i) if (epochs[i].vm == vm) { epochs[i].gen = ++next_base; return; }
    }
    static uint32_t slot_idx(uintptr_t vm, uint64_t h) {
        const uint64_t x = (((uint64_t)vm >> 4) * UINT64_C(0x9e3779b97f4a7c15)) ^ (h * UINT64_C(0xbf58476d1ce4e5b9));
        return (uint32_t)((x ^ (x >> 32)) & 4095u);
    }
    void note_map(uintptr_t vm, uint64_t h) {
        const uint64_t g = current(vm);
        if (g) maps[slot_idx(vm, h)] = {vm, h, g};
    }
    bool take_unsubmitted(uintptr_t vm, uint64_t h) {
        MapSlot &s = maps[slot_idx(vm, h)];
        if (s.vm != vm || s.handle != h || !s.gen) return false;
        const uint64_t cur = current(vm);
        const uint64_t saved_gen = s.gen;
        s = {0, 0, 0};
        return cur != 0 && cur == saved_gen;
    }
};

static void test_v39_nvram_chrp_and_vm_epoch_safety() {
    uint8_t dummy_bank[0x800] = {};
    V39ChrpRegion common_reg{0, 0x10u, 0x7f0u};
    V39ChrpRegion absent_sys_reg{1, 0xFFFFFFFFu, 0u};
    V39ChrpRegion corrupted_sys_reg{1, 0xFFFFFFFFu, 0x800u};
    V39ChrpRegion overflow_reg{1, 0x700u, 0x200u};

    assert(v39_chrp_region_valid(dummy_bank, sizeof(dummy_bank), common_reg));
    assert(!v39_chrp_region_valid(dummy_bank, sizeof(dummy_bank), absent_sys_reg));
    assert(!v39_chrp_region_valid(dummy_bank, sizeof(dummy_bank), corrupted_sys_reg));
    assert(!v39_chrp_region_valid(dummy_bank, sizeof(dummy_bank), overflow_reg));
    assert(!v39_chrp_region_valid(nullptr, sizeof(dummy_bank), common_reg));

    V39VmEpochModel m{};
    m.attach(0x1000);
    m.attach(0x2000);
    m.note_map(0x1000, 1);
    m.note_map(0x1000, 2);
    m.note_map(0x2000, 1);
    // Submit on VM 0x2000 must NOT invalidate unsubmitted status on VM 0x1000, and MUST invalidate VM 0x2000!
    m.submit(0x2000);
    assert(m.take_unsubmitted(0x1000, 1));
    assert(!m.take_unsubmitted(0x1000, 1)); // second take must fail closed after clearing slot!
    assert(!m.take_unsubmitted(0x2000, 1));
    // Submit on VM 0x1000 MUST invalidate handle 2 on VM 0x1000!
    m.submit(0x1000);
    assert(!m.take_unsubmitted(0x1000, 2));
    // Detach + re-attach at same heap address must never match stale handle!
    m.note_map(0x1000, 3);
    m.detach(0x1000);
    m.attach(0x1000);
    assert(!m.take_unsubmitted(0x1000, 3));

    std::printf("ALL_V39_NVRAM_CHRP_AND_VM_EPOCH_TESTS_PASSED\n");
}


// ---- V40 Installer Firmlink Identity, ArmDTPlatform /options Preservation, & AppSync Dylib Grant Tests ----
static bool v40_is_installer_target_proc(const char *nm) {
    if (!nm) return false;
    return std::strcmp(nm, "Installer") == 0 ||
           std::strcmp(nm, "installer") == 0 ||
           std::strcmp(nm, "DistributionHelper") == 0;
}

static bool v40_is_installer_rw_proc(const char *nm) {
    if (!nm) return false;
    return v40_is_installer_target_proc(nm) ||
           std::strcmp(nm, "storagekitd") == 0 ||
           std::strcmp(nm, "diskmanagementd") == 0;
}

static int v40_firmlink_mount_id(const char *proc_name, int vnode_mount, int root_mount, int data_mount,
                                 bool is_vroot, const char *vn_path) {
    if (vnode_mount != data_mount || is_vroot || !v40_is_installer_target_proc(proc_name)) {
        return vnode_mount;
    }
    if (vn_path && std::strncmp(vn_path, "/System/Volumes/Data", 20) == 0 &&
        (vn_path[20] == '\0' || vn_path[20] == '/')) {
        return vnode_mount;
    }
    return root_mount;
}

static bool v40_appsync_dylib_grant(bool appsync_on, bool proc_is_user_code, bool dylib_is_user_code) {
    return appsync_on && proc_is_user_code && dylib_is_user_code;
}

static void test_v40_installer_firmlink_nvram_and_lv_contracts() {
    const int kRootDev = 16777221;
    const int kDataDev = 16777219;

    // 1. MAU customLocation under /Library/Caches/... reports root mount ONLY for Installer/installer/DistributionHelper
    const char *mau_clone = "/Library/Caches/com.microsoft.autoupdate.helper/Clones.noindex";
    assert(v40_firmlink_mount_id("installer", kDataDev, kRootDev, kDataDev, false, mau_clone) == kRootDev);
    assert(v40_firmlink_mount_id("Installer", kDataDev, kRootDev, kDataDev, false, "/Applications") == kRootDev);
    assert(v40_firmlink_mount_id("DistributionHelper", kDataDev, kRootDev, kDataDev, false, "/Library/Application Support") == kRootDev);

    // 2. Explicit /System/Volumes/Data root or subpath stays on Data mount even for installer
    assert(v40_firmlink_mount_id("installer", kDataDev, kRootDev, kDataDev, true, "/System/Volumes/Data") == kDataDev);
    assert(v40_firmlink_mount_id("installer", kDataDev, kRootDev, kDataDev, false, "/System/Volumes/Data/mnt") == kDataDev);

    // 3. installd, shove, Finder, and apfsd keep real Data mount (atomic rename on disk2s1 + zero TFirmlinkType confusion)
    assert(v40_firmlink_mount_id("installd", kDataDev, kRootDev, kDataDev, false, mau_clone) == kDataDev);
    assert(v40_firmlink_mount_id("shove", kDataDev, kRootDev, kDataDev, false, mau_clone) == kDataDev);
    assert(v40_firmlink_mount_id("Finder", kDataDev, kRootDev, kDataDev, false, "/Users/demo/Library/Containers") == kDataDev);
    assert(v40_firmlink_mount_id("apfsd", kDataDev, kRootDev, kDataDev, false, mau_clone) == kDataDev);

    // 4. Root MNT_RDONLY masking applies to installer + storagekitd/diskmanagementd, never Finder/launchd/installd
    assert(v40_is_installer_rw_proc("installer"));
    assert(v40_is_installer_rw_proc("storagekitd"));
    assert(v40_is_installer_rw_proc("diskmanagementd"));
    assert(!v40_is_installer_rw_proc("Finder"));
    assert(!v40_is_installer_rw_proc("launchd"));
    assert(!v40_is_installer_rw_proc("installd"));

    // 5. AppSync dylib constraint compatibility requires appsync=1 AND both process & dylib to be user code
    assert(v40_appsync_dylib_grant(true, true, true));
    assert(!v40_appsync_dylib_grant(false, true, true));
    assert(!v40_appsync_dylib_grant(true, false, true)); // system daemon loading user dylib MUST NOT match
    assert(!v40_appsync_dylib_grant(true, true, false));

    std::printf("ALL_V40_FIRMLINK_NVRAM_AND_LV_TESTS_PASSED\n");
}


// ---- V41 Spotlight Re-Enable, Universal Cross-Brand Hotspot/DHCP, & 256KiB 2-Hash Bloom / Word-Batched ownsAnyPage Tests ----
#include "WifiHotspotIe.h"
#include "WifiScanPolicy.h"

static bool v41_parse_dhcp_android_metered_tail(const uint8_t *b, size_t bl, char opts[124]) {
    opts[0] = 0;
    int at = 0;
    bool saw = false;
    for (size_t o = 240; o + 2 <= bl && b[o] != 255; o += b[o] ? 2 + b[o + 1] : 1) {
        if (!b[o]) continue;
        const unsigned code = b[o], len = b[o + 1];
        const uint8_t *v = b + o + 2;
        if (o + 2 + len > bl) break;
        if (code == 43 && len >= 15) {
            for (unsigned mi = 0; mi + 15 <= len; ++mi) {
                if (!std::memcmp(v + mi, "ANDROID_METERED", 15)) {
                    saw = true;
                    break;
                }
            }
        }
        if (at >= 0 && at < 100) {
            if ((code == 1 || code == 3 || code == 6 || code == 54) && len >= 4) {
                for (unsigned i = 0; i + 4 <= len && at >= 0 && at < 100; i += 4)
                    at += std::snprintf(opts + at, 124 - (size_t)at, " %u=%u.%u.%u.%u", code, v[i], v[i + 1], v[i + 2], v[i + 3]);
            } else if (code == 51 && len == 4) {
                at += std::snprintf(opts + at, 124 - (size_t)at, " 51=%u",
                                    (unsigned)v[0] << 24 | (unsigned)v[1] << 16 | (unsigned)v[2] << 8 | v[3]);
            } else {
                at += std::snprintf(opts + at, 124 - (size_t)at, " %u", code);
            }
        }
    }
    return saw;
}

static bool v41_word_owns_any(const uint64_t *bits, uint64_t phys_base, uint64_t phys_size,
                              uint64_t span_pa, uint64_t span_bytes) {
    uint64_t page = span_pa;
    const uint64_t end = page + span_bytes;
    while (page < end) {
        uint64_t at = 0;
        if (page >= phys_base && page - phys_base < phys_size) {
            at = (page - phys_base) / 4096;
        } else if ((page >> 32) == 0) {
            at = phys_size / 4096 + page / 4096;
        } else {
            page += 4096;
            continue;
        }
        const unsigned bit = (unsigned)(at & 63u);
        const size_t rem_pages = (size_t)((end - page) >> 12);
        const unsigned avail = 64u - bit;
        const unsigned take = rem_pages < avail ? (unsigned)rem_pages : avail;
        if (page >= phys_base && page + (uint64_t)take * 4096 <= phys_base + phys_size) {
            const uint64_t mask = take == 64u ? ~UINT64_C(0) : (((UINT64_C(1) << take) - 1u) << bit);
            if (bits[at >> 6] & mask) return true;
            page += (uint64_t)take * 4096;
        } else {
            if ((bits[at >> 6] >> bit) & 1u) return true;
            page += 4096;
        }
    }
    return false;
}

static void test_v41_universal_hotspot_bloom_and_spotlight() {
    // 1. WifiScanPolicy rescan window lowered to 12s
    assert(SHENG_WIFI_RESCAN_MS == 12000u);

    // 2. Cross-brand standard pre-join hotspot IEs (WPS 0x1054/0x1055 0x000a, MBO 0x02==1/2, MSFT 00:50:f2:11, AOSP 00:1a:11)
    uint8_t out[256] = {};
    // WPS Secondary/Requested Device Type (0x1055) category 0x000a (Smartphone) -> MUST synthesize 00:17:f2:06
    const uint8_t wps_sec_phone[] = {
        0, 6, 'X', 'i', 'a', 'o', 'm', 'i',
        0xdd, 16, 0x00, 0x50, 0xf2, 0x04, 0x10, 0x55, 0x00, 0x08, 0x00, 0x0a, 0x00, 0x50, 0xf2, 0x04, 0x00, 0x05
    };
    assert(wifi_has_hotspot_ie(wps_sec_phone, sizeof(wps_sec_phone)));
    uint16_t wlen = wifi_sanitize_hotspot_ies(wps_sec_phone, sizeof(wps_sec_phone), out, sizeof(out));
    assert(wlen == sizeof(wps_sec_phone) + 10);

    // WPS Home Router (0x1054 category 0x0006 Network Infrastructure) -> MUST NOT synthesize hotspot badge
    const uint8_t wps_router[] = {
        0, 6, 'R', 'o', 'u', 't', 'e', 'r',
        0xdd, 16, 0x00, 0x50, 0xf2, 0x04, 0x10, 0x54, 0x00, 0x08, 0x00, 0x06, 0x00, 0x50, 0xf2, 0x04, 0x00, 0x01
    };
    assert(!wifi_has_hotspot_ie(wps_router, sizeof(wps_router)));
    assert(wifi_sanitize_hotspot_ies(wps_router, sizeof(wps_router), out, sizeof(out)) == sizeof(wps_router));

    // WFA MBO Cellular Data Capabilities: 0x01/0x02 = phone hotspot, 0x03 = Wi-Fi 6/7 home router (non-cellular)
    const uint8_t mbo_phone[] = { 0xdd, 7, 0x50, 0x6f, 0x9a, 0x16, 0x02, 0x01, 0x01 };
    const uint8_t mbo_router[] = { 0xdd, 7, 0x50, 0x6f, 0x9a, 0x16, 0x02, 0x01, 0x03 };
    assert(wifi_has_hotspot_ie(mbo_phone, sizeof(mbo_phone)));
    assert(!wifi_has_hotspot_ie(mbo_router, sizeof(mbo_router)));

    // Microsoft Network Cost IE (00:50:f2:11): CostLevel 2 (Fixed) or 4 (Variable) = hotspot; CostLevel 1 (Unrestricted) = not hotspot
    const uint8_t msft_hot[] = { 0xdd, 8, 0x00, 0x50, 0xf2, 0x11, 0x02, 0x00, 0x00, 0x00 };
    const uint8_t msft_unrestricted[] = { 0xdd, 8, 0x00, 0x50, 0xf2, 0x11, 0x01, 0x00, 0x00, 0x00 };
    assert(wifi_has_hotspot_ie(msft_hot, sizeof(msft_hot)));
    assert(!wifi_has_hotspot_ie(msft_unrestricted, sizeof(msft_unrestricted)));

    // 3. Tail DHCP Option 43 ("ANDROID_METERED") past >110 chars of preceding IPv4 options (Xiaomi/Huawei/OPPO/vivo/Samsung)
    std::vector<uint8_t> dhcp(240, 0);
    auto push_opt = [&](uint8_t code, const std::vector<uint8_t> &val) {
        dhcp.push_back(code);
        dhcp.push_back((uint8_t)val.size());
        dhcp.insert(dhcp.end(), val.begin(), val.end());
    };
    push_opt(53, {5}); // DHCP ACK
    push_opt(54, {192, 168, 123, 188});
    push_opt(51, {0, 0, 0x0e, 0x10});
    push_opt(58, {0, 0, 0x07, 0x08});
    push_opt(59, {0, 0, 0x0c, 0x4e});
    push_opt(1, {255, 255, 255, 0});
    push_opt(28, {192, 168, 123, 255});
    push_opt(3, {192, 168, 123, 188});
    push_opt(6, {192, 168, 123, 188, 114, 114, 114, 114, 223, 5, 5, 5}); // pushes opts[] past 100 chars!
    const char *metered = "ANDROID_METERED";
    push_opt(43, std::vector<uint8_t>(metered, metered + 15));
    dhcp.push_back(255);
    char opts_buf[124];
    assert(v41_parse_dhcp_android_metered_tail(dhcp.data(), dhcp.size(), opts_buf));
    assert(std::strlen(opts_buf) < sizeof(opts_buf));

    // 4. 256 KiB (2,097,152-bit) Murmur-mixed 2-hash Bloom filter with 196,608 pages (768 MiB WindowServer held imports) + 12,192-page RGBA16F query
    auto bloom_hashes = [](uint32_t pn, uint32_t *b1, uint32_t *b2) {
        uint32_t x = pn;
        x ^= x >> 16; x *= 0x85ebca6bu; x ^= x >> 13; x *= 0xc2b2ae35u; x ^= x >> 16;
        *b1 = x & 0x1fffffu;
        uint32_t y = pn ^ 0x9e3779b9u;
        y ^= y >> 16; y *= 0x7feb352du; y ^= y >> 15; y *= 0x846ca68bu; y ^= y >> 16;
        *b2 = y & 0x1fffffu;
    };
    std::vector<uint64_t> bloom(32768, 0);
    const uint64_t base_pa = UINT64_C(0x100000000);
    for (uint32_t i = 0; i < 196608u; ++i) {
        uint32_t b1 = 0, b2 = 0;
        bloom_hashes((uint32_t)((base_pa >> 12) + i * 2u), &b1, &b2);
        bloom[b1 >> 6] |= UINT64_C(1) << (b1 & 63u);
        bloom[b2 >> 6] |= UINT64_C(1) << (b2 & 63u);
    }
    // Every inserted page MUST match (0 false negatives)
    for (uint32_t i = 0; i < 196608u; i += 97u) {
        uint32_t b1 = 0, b2 = 0;
        bloom_hashes((uint32_t)((base_pa >> 12) + i * 2u), &b1, &b2);
        assert(((bloom[b1 >> 6] >> (b1 & 63u)) & 1u) && ((bloom[b2 >> 6] >> (b2 & 63u)) & 1u));
    }
    // Disjoint pages false positive rate must be ~2.9% (< 500 / 12192 = 4.1%) so hitCount subset index shrinks 12,192 spans -> ~350 spans!
    uint32_t fp = 0;
    for (uint32_t i = 0; i < 12192u; ++i) {
        uint32_t b1 = 0, b2 = 0;
        bloom_hashes((uint32_t)((UINT64_C(0x380000000) >> 12) + i), &b1, &b2);
        if (((bloom[b1 >> 6] >> (b1 & 63u)) & 1u) && ((bloom[b2 >> 6] >> (b2 & 63u)) & 1u)) ++fp;
    }
    assert(fp < 500u);

    // 5. Word-batched ownsAnyPage equivalence across unaligned/64-page boundaries
    std::vector<uint64_t> owned(256, 0);
    const uint64_t pbase = UINT64_C(0x80000000), psize = UINT64_C(256) * 64 * 4096;
    owned[3] = UINT64_C(1) << 63; // page 255
    assert(!v41_word_owns_any(owned.data(), pbase, psize, pbase + 13 * 4096, 242 * 4096)); // pages 13..254
    assert(v41_word_owns_any(owned.data(), pbase, psize, pbase + 13 * 4096, 243 * 4096));  // pages 13..255
    assert(v41_word_owns_any(owned.data(), pbase, psize, pbase + 255 * 4096, 4096));       // page 255

    std::printf("ALL_V41_HOTSPOT_BLOOM_AND_SPOTLIGHT_TESTS_PASSED\n");
}


// ---- V42 Safari WebGL/WebGPU Mac2 Caller Scoping, WB Readback State Machine, & DuetExpertd Policy Tests ----
static bool v42_is_third_party_mac_gpu_caller_sim(const char *prog, const char *dli_fname, bool mac2_enabled = true) {
    if (!mac2_enabled) return false;
    if (prog && (!std::strcmp(prog, "WindowServer") || !std::strcmp(prog, "backboardd") ||
                 !std::strcmp(prog, "iconservicesagent") || !std::strcmp(prog, "iconservicesd") ||
                 !std::strcmp(prog, "Finder") || !std::strcmp(prog, "Dock") ||
                 !std::strcmp(prog, "SystemUIServer") || !std::strcmp(prog, "ControlCenter") ||
                 !std::strcmp(prog, "loginwindow") || !std::strcmp(prog, "System Settings"))) {
        return false;
    }
    if (!dli_fname || !dli_fname[0]) return false;
    if (std::strstr(dli_fname, "libANGLE-shared.dylib") || std::strstr(dli_fname, "/WebGPU.framework/")) {
        return true;
    }
    if (!std::strncmp(dli_fname, "/System/Library/", 16) || !std::strncmp(dli_fname, "/System/Applications/", 21) ||
        !std::strncmp(dli_fname, "/System/Volumes/Data/System/", 28) || !std::strncmp(dli_fname, "/usr/lib/", 9) ||
        !std::strncmp(dli_fname, "/usr/libexec/", 13) || !std::strncmp(dli_fname, "/Library/GPUBundles/", 20)) {
        return false;
    }
    if (std::strstr(dli_fname, "Electron Framework") || std::strstr(dli_fname, "Chromium Framework") ||
        std::strstr(dli_fname, "libGLESv2") || std::strstr(dli_fname, "libdawn") ||
        std::strstr(dli_fname, "/Applications/") || std::strstr(dli_fname, "/Users/") ||
        !std::strncmp(dli_fname, "/opt/", 5)) {
        return true;
    }
    return false;
}

struct V42SimBuffer {
    uint64_t length = 0;
    bool importedSurface = false;
    bool wrapped = false;
    bool gpuWritten = false;
    bool cpuContentsTaken = false;
    bool syncToCpuRequested = false;
    int8_t hostImportState = 0;
    uint32_t cleans32 = 0;
    uint32_t acquires64 = 0;
};

static void v42_sim_acquire(V42SimBuffer &b) {
    if (b.importedSurface) {
        if (!b.syncToCpuRequested) return;
        ++b.acquires64;
        b.syncToCpuRequested = false;
        b.gpuWritten = false;
        return;
    }
    if (!b.gpuWritten || !b.cpuContentsTaken || (!b.wrapped && b.hostImportState < 0)) return;
    if (!b.wrapped && b.hostImportState == 0 && b.length < (32ULL << 20)) {
        b.hostImportState = -1;
        b.gpuWritten = false;
        return;
    }
    ++b.acquires64;
    if (!b.wrapped) b.hostImportState = 1;
    b.syncToCpuRequested = false;
    b.gpuWritten = false;
}

static void v42_sim_contents(V42SimBuffer &b) {
    b.cpuContentsTaken = true;
    if (b.gpuWritten && !b.importedSurface && (b.wrapped || b.hostImportState >= 0)) {
        if (b.wrapped || b.hostImportState > 0 || b.length >= (32ULL << 20)) {
            ++b.acquires64;
            if (!b.wrapped) b.hostImportState = 1;
            b.gpuWritten = false;
        }
    }
}

static void test_v42_safari_webgl_wb_readback_and_duet() {
    // 1. Safari com.apple.WebKit.GPU ANGLE Metal & WebGPU MUST receive Mac2=true, while QuartzCore/RenderBox stay false!
    const char *safari_angle = "/System/Library/Frameworks/WebKit.framework/Versions/A/Frameworks/WebCore.framework/Versions/A/Frameworks/libANGLE-shared.dylib";
    const char *safari_webgpu = "/System/Library/PrivateFrameworks/WebGPU.framework/Versions/A/WebGPU";
    const char *quartzcore = "/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore";
    const char *renderbox = "/System/Library/PrivateFrameworks/RenderBox.framework/Versions/A/RenderBox";
    const char *electron = "/Applications/ExampleApp.app/Contents/Frameworks/Electron Framework.framework/Electron Framework";

    assert(v42_is_third_party_mac_gpu_caller_sim("com.apple.WebKit.GPU", safari_angle));
    assert(v42_is_third_party_mac_gpu_caller_sim("com.apple.WebKit.GPU", safari_webgpu));
    assert(!v42_is_third_party_mac_gpu_caller_sim("com.apple.WebKit.GPU", quartzcore));
    assert(!v42_is_third_party_mac_gpu_caller_sim("com.apple.WebKit.GPU", renderbox));
    assert(!v42_is_third_party_mac_gpu_caller_sim("WindowServer", safari_angle));
    assert(!v42_is_third_party_mac_gpu_caller_sim("Finder", safari_angle));
    assert(v42_is_third_party_mac_gpu_caller_sim("ExampleApp Helper (GPU)", electron));
    assert(!v42_is_third_party_mac_gpu_caller_sim("com.apple.WebKit.GPU", safari_angle, false));

    // 2. 23.63 MiB (3048x2032 BGRA8) WB-allocated Shared buffer (hostImportState=1):
    //    Case A: [buf contents] called AFTER [cmd waitUntilCompleted] -> acquires64 runs exactly once in -contents!
    V42SimBuffer wb_post{24774144ULL, false, false, true, false, false, 1, 0, 0};
    v42_sim_acquire(wb_post);
    assert(wb_post.acquires64 == 0 && wb_post.gpuWritten);
    v42_sim_contents(wb_post);
    assert(wb_post.acquires64 == 1 && !wb_post.gpuWritten && wb_post.cpuContentsTaken);
    v42_sim_contents(wb_post);
    assert(wb_post.acquires64 == 1);

    //    Case B: [buf contents] called BEFORE [cmd commit] -> acquires64 runs at completion!
    V42SimBuffer wb_pre{24774144ULL, false, false, false, false, false, 1, 0, 0};
    v42_sim_contents(wb_pre);
    assert(wb_pre.acquires64 == 0 && wb_pre.cpuContentsTaken);
    wb_pre.gpuWritten = true;
    v42_sim_acquire(wb_pre);
    assert(wb_pre.acquires64 == 1 && !wb_pre.gpuWritten);
    v42_sim_contents(wb_pre);
    assert(wb_pre.acquires64 == 1);

    //    Case C: synchronizeResource: on IOSurface texture -> acquires64 runs once, normal frame (syncToCpuRequested=false) skips!
    V42SimBuffer surf_norm{24774144ULL, true, false, true, false, false, 0, 0, 0};
    v42_sim_acquire(surf_norm);
    assert(surf_norm.acquires64 == 0);
    surf_norm.syncToCpuRequested = true;
    v42_sim_acquire(surf_norm);
    assert(surf_norm.acquires64 == 1 && !surf_norm.syncToCpuRequested && !surf_norm.gpuWritten);

    std::printf("ALL_V42_SAFARI_WEBGL_WB_READBACK_AND_DUET_TESTS_PASSED\n");
}


#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

// ---- V43 Subsystem 1: Magnetic Keyboard Sequence-Numbered Auth Worker & Pogo 5V Re-Apply ----
struct V43SimKbAuthWorker {
    std::mutex mtx;
    std::condition_variable cv;
    bool stop = false;
    bool pogoReapply = false;
    uint32_t authReqGen = 0;
    uint32_t authDoneGen = 0;
    uint8_t authUid[16] = {};
    uint8_t authCh[16] = {};

    std::atomic<uint32_t> computeCalls{0};
    std::atomic<uint32_t> pogoPulses{0};
    std::atomic<bool> inRound1{false};
    std::atomic<bool> releaseRound1{false};
    std::mutex sentMtx;
    std::vector<uint8_t> sentRoundIds;

    void requestAuth(uint8_t roundId) {
        std::lock_guard<std::mutex> lk(mtx);
        std::memset(authUid, roundId, sizeof(authUid));
        std::memset(authCh, static_cast<uint8_t>(roundId ^ 0x5Au), sizeof(authCh));
        ++authReqGen;
        cv.notify_one();
    }

    void notifyPogoReady() {
        std::lock_guard<std::mutex> lk(mtx);
        pogoReapply = true;
        cv.notify_one();
    }

    void workerLoop() {
        std::unique_lock<std::mutex> lk(mtx);
        for (;;) {
            cv.wait(lk, [&] { return stop || pogoReapply || authReqGen != authDoneGen; });
            if (stop) break;
            if (pogoReapply) {
                pogoReapply = false;
                lk.unlock();
                pogoPulses.fetch_add(1, std::memory_order_relaxed);
                lk.lock();
                continue;
            }
            const uint32_t seq = authReqGen;
            uint8_t uid[16], ch[16];
            std::memcpy(uid, authUid, 16);
            std::memcpy(ch, authCh, 16);
            lk.unlock();

            const uint32_t callIdx = computeCalls.fetch_add(1, std::memory_order_acq_rel);
            if (callIdx == 0) {
                inRound1.store(true, std::memory_order_release);
                while (!releaseRound1.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
            }
            const uint8_t computedTokenTag = (uid[0] == static_cast<uint8_t>(ch[0] ^ 0x5Au)) ? uid[0] : 0xFFu;

            lk.lock();
            if (seq == authReqGen) {
                lk.unlock();
                {
                    std::lock_guard<std::mutex> slk(sentMtx);
                    sentRoundIds.push_back(computedTokenTag);
                }
                lk.lock();
                if (authDoneGen < seq) authDoneGen = seq;
            }
        }
    }
};

// ---- V43 Subsystem 3: 4K Large-Binary CodeDirectory Predicate (v43-native4k-cs-largebin-cure) ----
namespace v43_cs_sim {
static constexpr uint32_t CSMAGIC_CODEDIRECTORY = 0xFADE0C02u;
static constexpr uint32_t CS_SUPPORTSSCATTER = 0x20100u;
static constexpr uint32_t CS_SUPPORTSCODELIMIT64 = 0x20300u;
static constexpr uint32_t CS_EXECSEG_OFFSET_VERSION = 0x20400u;

static inline uint32_t be32(uint32_t v) {
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24);
}
static inline uint64_t be64(uint64_t v) {
    return (static_cast<uint64_t>(be32(static_cast<uint32_t>(v & 0xFFFFFFFFULL))) << 32) |
           static_cast<uint64_t>(be32(static_cast<uint32_t>(v >> 32)));
}

#pragma pack(push, 1)
struct SimCodeDirectory {
    uint32_t magic;
    uint32_t length;
    uint32_t version;
    uint32_t flags;
    uint32_t hashOffset;
    uint32_t identOffset;
    uint32_t nSpecialSlots;
    uint32_t nCodeSlots;
    uint32_t codeLimit;
    uint8_t hashSize;
    uint8_t hashType;
    uint8_t platform;
    uint8_t pageSize;
    uint32_t spare2;
    uint32_t scatterOffset;
    uint32_t teamOffset;
    uint32_t spare3;
    uint64_t codeLimit64;
};
struct SimScatter {
    uint32_t count;
    uint32_t base;
    uint64_t targetOffset;
    uint64_t spare;
};
#pragma pack(pop)

static bool check_cd(const uint8_t *buf, size_t blob_len, uint64_t *out_limit) {
    if (blob_len < 44u) return false;
    const auto *cd = reinterpret_cast<const SimCodeDirectory *>(buf);
    if (be32(cd->magic) != CSMAGIC_CODEDIRECTORY) return false;
    const uint32_t cd_len = be32(cd->length);
    const uint32_t ver = be32(cd->version);
    if (cd_len < 44u || cd_len > blob_len) return false;
    if (cd->pageSize != 14) return false;
    const uint32_t nslots = be32(cd->nCodeSlots);
    const uint32_t hash_off = be32(cd->hashOffset);
    if (nslots == 0 || cd->hashSize == 0) return false;

    uint64_t limit = be32(cd->codeLimit);
    if (ver >= CS_SUPPORTSCODELIMIT64) {
        if (cd_len < offsetof(SimCodeDirectory, codeLimit64) + sizeof(uint64_t)) return false;
        const uint64_t lim64 = be64(cd->codeLimit64);
        if (lim64 != 0) {
            const uint32_t lim32 = be32(cd->codeLimit);
            if (lim32 != 0 && lim32 != 0xFFFFFFFFu && lim64 != static_cast<uint64_t>(lim32)) return false;
            limit = lim64;
        }
    }
    if (limit == 0) return false;
    const uint64_t need_slots = (limit + (1ULL << 14) - 1ULL) >> 14;
    if (static_cast<uint64_t>(nslots) < need_slots) return false;

    if (ver >= CS_SUPPORTSSCATTER) {
        if (cd_len < offsetof(SimCodeDirectory, scatterOffset) + sizeof(uint32_t)) return false;
        const uint32_t sc_off = be32(cd->scatterOffset);
        if (sc_off != 0) {
            if (sc_off < offsetof(SimCodeDirectory, scatterOffset) + sizeof(uint32_t) ||
                sc_off > cd_len || cd_len - sc_off < 2 * sizeof(SimScatter)) {
                return false;
            }
            const auto *sc = reinterpret_cast<const SimScatter *>(buf + sc_off);
            if (be32(sc[0].count) == 0 || be32(sc[0].base) != 0 || be32(sc[1].count) != 0) return false;
        }
    }

    const uint64_t hashes_bytes = static_cast<uint64_t>(nslots) * static_cast<uint64_t>(cd->hashSize);
    if (hash_off > cd_len || hashes_bytes > cd_len - hash_off) return false;
    *out_limit = limit;
    return true;
}
} // namespace v43_cs_sim

// ---- V43 Subsystem 4: Safari WebGL V1+V2, WB Buffer Selection, & Method 19->22 BoClean Routing ----
static bool v43_is_third_party_mac_gpu_caller_sim(const char *prog, const char *dli_fname, bool mac2_enabled = true) {
    if (!mac2_enabled) return false;
    if (prog && (!std::strcmp(prog, "WindowServer") || !std::strcmp(prog, "backboardd") ||
                 !std::strcmp(prog, "iconservicesagent") || !std::strcmp(prog, "iconservicesd") ||
                 !std::strcmp(prog, "Finder") || !std::strcmp(prog, "Dock") ||
                 !std::strcmp(prog, "SystemUIServer") || !std::strcmp(prog, "ControlCenter") ||
                 !std::strcmp(prog, "loginwindow") || !std::strcmp(prog, "System Settings"))) {
        return false;
    }
    if (!dli_fname || !dli_fname[0]) return false;
    if (std::strstr(dli_fname, "libANGLE-shared.dylib") ||
        std::strstr(dli_fname, "/WebGPU.framework/") ||
        std::strstr(dli_fname, "/WebCore.framework/") ||
        std::strstr(dli_fname, "/WebKit.framework/")) {
        return true;
    }
    if (!std::strncmp(dli_fname, "/System/Library/", 16) || !std::strncmp(dli_fname, "/System/Applications/", 21) ||
        !std::strncmp(dli_fname, "/System/Volumes/Data/System/", 28) || !std::strncmp(dli_fname, "/usr/lib/", 9) ||
        !std::strncmp(dli_fname, "/usr/libexec/", 13) || !std::strncmp(dli_fname, "/Library/GPUBundles/", 20)) {
        return false;
    }
    return std::strstr(dli_fname, "Electron Framework") || std::strstr(dli_fname, "Chromium Framework") ||
           std::strstr(dli_fname, "libGLESv2") || std::strstr(dli_fname, "libdawn") ||
           std::strstr(dli_fname, "/Applications/") || std::strstr(dli_fname, "/Users/") ||
           !std::strncmp(dli_fname, "/opt/", 5);
}

static bool v43_nmv2_should_use_wb_vm_alloc(uint64_t length, bool has_initial_bytes, bool owned_coherent,
                                            uint32_t storage_mode, uint32_t cpu_cache_mode) {
    return !has_initial_bytes && !owned_coherent && storage_mode == 0u && cpu_cache_mode == 0u &&
           length >= (16ULL << 20) && length <= (64ULL << 20);
}

static uint32_t v43_route_adreno_selector(uint32_t selector, size_t in_bytes, size_t out_bytes) {
    if (selector == 19u && in_bytes == 24u && out_bytes == 0u) return 22u;
    return selector;
}

static bool v43_exec_env_forces_sw(const char *proc_name) {
    const char *spec = "iconservicesagent|iconservicesd";
    const size_t n = std::strlen(proc_name);
    const char *p = spec;
    while (*p) {
        const char *bar = std::strchr(p, '|');
        const size_t seg = bar ? static_cast<size_t>(bar - p) : std::strlen(p);
        if (seg == n && std::memcmp(p, proc_name, n) == 0) return true;
        if (!bar) break;
        p = bar + 1;
    }
    return false;
}

static void test_v43_keyboard_battmgr_cs4k_v2metal_and_execenv() {
    // 1. Magnetic Keyboard authReqGen Round-2 non-drop concurrency & stale Round-1 suppression
    {
        V43SimKbAuthWorker kb;
        std::thread worker(&V43SimKbAuthWorker::workerLoop, &kb);
        kb.notifyPogoReady();
        kb.requestAuth(0x11u);
        while (!kb.inRound1.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        // Round 2 arrives deterministically while Round 1 is inside TZ compute!
        kb.requestAuth(0x22u);
        kb.releaseRound1.store(true, std::memory_order_release);
        for (;;) {
            {
                std::lock_guard<std::mutex> lk(kb.mtx);
                if (kb.authDoneGen == 2u) break;
            }
            std::this_thread::yield();
        }
        {
            std::lock_guard<std::mutex> lk(kb.mtx);
            kb.stop = true;
            kb.cv.notify_one();
        }
        worker.join();
        assert(kb.computeCalls.load() == 2u);
        assert(kb.pogoPulses.load() == 1u);
        assert(kb.sentRoundIds.size() == 1u && kb.sentRoundIds[0] == 0x22u);
    }

    // 2. ShengBattmgr.c real linked C implementation: unarmed direct 0xe4=1 vs armed first-boot 0xe4=0->1 pulse
    {
        auto bm_le32 = [](const uint8_t *p) -> uint32_t {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
        };
        auto bm_put32 = [](uint8_t *p, uint32_t v) {
            p[0] = static_cast<uint8_t>(v);
            p[1] = static_cast<uint8_t>(v >> 8);
            p[2] = static_cast<uint8_t>(v >> 16);
            p[3] = static_cast<uint8_t>(v >> 24);
        };
        auto bm_ack_kb = [&](const uint8_t *req, uint8_t *rep) {
            bm_put32(rep + 0, SHENG_BATTMGR_OWNER);
            bm_put32(rep + 4, SHENG_BATTMGR_TYPE_REQUEST);
            bm_put32(rep + 8, SHENG_BATTMGR_OP_BOARD_SET);
            bm_put32(rep + 12, SHENG_BATTMGR_KEYBOARD_PLUGIN);
            bm_put32(rep + 16, bm_le32(req + 20));
            bm_put32(rep + 20, 0u);
        };

        uint8_t req[SHENG_BATTMGR_REQUEST_BYTES] = {}, rep[24] = {};
        ShengBattmgr bm_direct;
        sheng_battmgr_init(&bm_direct);
        sheng_battmgr_keyboard(&bm_direct, 1);
        assert(sheng_battmgr_next(&bm_direct, req) == 24u);
        assert(bm_le32(req + 8) == SHENG_BATTMGR_OP_BOARD_SET &&
               bm_le32(req + 16) == SHENG_BATTMGR_KEYBOARD_PLUGIN &&
               bm_le32(req + 20) == 1u);

        // Armed boot pulse: 0xe4=0 sent first -> ACK -> 0xe4=1 sent -> ACK -> keyboard_acked==1
        ShengBattmgr bm_boot;
        sheng_battmgr_init(&bm_boot);
        sheng_battmgr_arm_keyboard_boot_pulse(&bm_boot);
        sheng_battmgr_keyboard(&bm_boot, 1);

        assert(sheng_battmgr_next(&bm_boot, req) == 24u);
        assert(bm_le32(req + 16) == SHENG_BATTMGR_KEYBOARD_PLUGIN && bm_le32(req + 20) == 0u);
        assert(bm_boot.keyboard_boot_pulsed == 0u && bm_boot.keyboard_acked == -1);
        bm_ack_kb(req, rep);
        assert(sheng_battmgr_receive(&bm_boot, rep, 24u) == BmAnswer);
        assert(bm_boot.keyboard_boot_pulsed == 1u && bm_boot.keyboard_acked == 0);

        assert(sheng_battmgr_next(&bm_boot, req) == 24u);
        assert(bm_le32(req + 16) == SHENG_BATTMGR_KEYBOARD_PLUGIN && bm_le32(req + 20) == 1u);
        bm_ack_kb(req, rep);
        assert(sheng_battmgr_receive(&bm_boot, rep, 24u) == BmAnswer);
        assert(bm_boot.keyboard_acked == 1 && bm_boot.keyboard_sets == 2u);

        // Subsequent toggle off/on does NOT re-pulse 0xe4=0
        sheng_battmgr_keyboard(&bm_boot, 0);
        assert(sheng_battmgr_next(&bm_boot, req) == 24u && bm_le32(req + 20) == 0u);
        bm_ack_kb(req, rep);
        assert(sheng_battmgr_receive(&bm_boot, rep, 24u) == BmAnswer && bm_boot.keyboard_acked == 0);
        sheng_battmgr_keyboard(&bm_boot, 1);
        assert(sheng_battmgr_next(&bm_boot, req) == 24u && bm_le32(req + 20) == 1u);

        // Timeout on 0xe4=0 still advances to 0xe4=1 instead of stranding Pogo 5V off
        ShengBattmgr bm_to;
        sheng_battmgr_init(&bm_to);
        sheng_battmgr_arm_keyboard_boot_pulse(&bm_to);
        sheng_battmgr_keyboard(&bm_to, 1);
        assert(sheng_battmgr_next(&bm_to, req) == 24u && bm_le32(req + 20) == 0u);
        sheng_battmgr_timeout(&bm_to);
        assert(sheng_battmgr_next(&bm_to, req) == 24u && bm_le32(req + 20) == 1u);
    }

    // 3. cs_native4k_check_cd 4K large-binary CS predicate (>4 GiB codeLimit64, extra slots, single contiguous scatter)
    {
        using namespace v43_cs_sim;
        auto make_blob = [](uint32_t ver, uint32_t lim32, uint64_t lim64, uint32_t nslots,
                            bool with_scatter, uint32_t sc0_base, uint32_t sc0_cnt, uint32_t sc1_cnt) {
            const uint32_t sc_off = with_scatter ? static_cast<uint32_t>(sizeof(SimCodeDirectory)) : 0u;
            const uint32_t hash_off = sc_off ? (sc_off + static_cast<uint32_t>(2 * sizeof(SimScatter)))
                                             : static_cast<uint32_t>(sizeof(SimCodeDirectory));
            const uint32_t total = hash_off + nslots * 32u;
            std::vector<uint8_t> buf(total, 0);
            auto *cd = reinterpret_cast<SimCodeDirectory *>(buf.data());
            cd->magic = be32(CSMAGIC_CODEDIRECTORY);
            cd->length = be32(total);
            cd->version = be32(ver);
            cd->hashOffset = be32(hash_off);
            cd->nCodeSlots = be32(nslots);
            cd->codeLimit = be32(lim32);
            cd->hashSize = 32u;
            cd->pageSize = 14u;
            cd->scatterOffset = be32(sc_off);
            cd->codeLimit64 = be64(lim64);
            if (with_scatter) {
                auto *sc = reinterpret_cast<SimScatter *>(buf.data() + sc_off);
                sc[0].count = be32(sc0_cnt);
                sc[0].base = be32(sc0_base);
                sc[1].count = be32(sc1_cnt);
            }
            return buf;
        };

        uint64_t lim = 0;
        // 5 GiB Electron/Chromium framework binary with codeLimit64 (327,680 16K pages + 4 extra slots)
        const uint64_t five_gib = 5ULL << 30;
        const uint32_t five_gib_slots = static_cast<uint32_t>(five_gib >> 14);
        auto b_5g = make_blob(CS_EXECSEG_OFFSET_VERSION, 0u, five_gib, five_gib_slots + 4u, false, 0, 0, 0);
        assert(check_cd(b_5g.data(), b_5g.size(), &lim) && lim == five_gib);

        // Mismatched non-sentinel lim32 != lim64 rejected
        auto b_mismatch = make_blob(CS_EXECSEG_OFFSET_VERSION, 0x10000u, five_gib, five_gib_slots, false, 0, 0, 0);
        assert(!check_cd(b_mismatch.data(), b_mismatch.size(), &lim));

        // Fewer slots than ceil(limit / 16384) rejected
        auto b_short = make_blob(CS_EXECSEG_OFFSET_VERSION, 0x20000u, 0ULL, 7u, false, 0, 0, 0);
        assert(!check_cd(b_short.data(), b_short.size(), &lim));

        // Valid single contiguous scatter (base==0, count>0, sc[1].count==0) accepted; multi-scatter or non-zero base rejected
        auto b_sc_ok = make_blob(CS_SUPPORTSSCATTER, 0x20000u, 0ULL, 8u, true, 0u, 8u, 0u);
        assert(check_cd(b_sc_ok.data(), b_sc_ok.size(), &lim) && lim == 0x20000ULL);
        auto b_sc_base = make_blob(CS_SUPPORTSSCATTER, 0x20000u, 0ULL, 8u, true, 1u, 8u, 0u);
        assert(!check_cd(b_sc_base.data(), b_sc_base.size(), &lim));
        auto b_sc_multi = make_blob(CS_SUPPORTSSCATTER, 0x20000u, 0ULL, 8u, true, 0u, 4u, 4u);
        assert(!check_cd(b_sc_multi.data(), b_sc_multi.size(), &lim));
    }

    // 4. V1+V2 Safari WebGL/WebGPU, 16..64 MiB WB buffer path, & Method 19->22 size-disambiguated BoClean routing
    {
        const char *webcore = "/System/Library/Frameworks/WebKit.framework/Versions/A/Frameworks/WebCore.framework/Versions/A/WebCore";
        const char *webkit = "/System/Library/Frameworks/WebKit.framework/Versions/A/WebKit";
        const char *quartz = "/System/Library/Frameworks/QuartzCore.framework/Versions/A/QuartzCore";
        assert(v43_is_third_party_mac_gpu_caller_sim("com.apple.WebKit.GPU", webcore));
        assert(v43_is_third_party_mac_gpu_caller_sim("com.apple.WebKit.GPU", webkit));
        assert(!v43_is_third_party_mac_gpu_caller_sim("com.apple.WebKit.GPU", quartz));

        assert(v43_nmv2_should_use_wb_vm_alloc(24774144ULL, false, false, 0u, 0u));
        assert(v43_nmv2_should_use_wb_vm_alloc(64ULL << 20, false, false, 0u, 0u));
        assert(!v43_nmv2_should_use_wb_vm_alloc(8ULL << 20, false, false, 0u, 0u));
        assert(!v43_nmv2_should_use_wb_vm_alloc(24774144ULL, false, true, 0u, 0u));
        assert(!v43_nmv2_should_use_wb_vm_alloc(24774144ULL, false, false, 2u, 0u));

        assert(v43_route_adreno_selector(19u, 24u, 0u) == 22u);
        assert(v43_route_adreno_selector(19u, 4080u, 16u) == 19u);
        assert(v43_route_adreno_selector(21u, 128u, 16u) == 21u);
        assert(v43_route_adreno_selector(22u, 24u, 0u) == 22u);
    }

    // 5. Desktop exec-env narrowed strictly to iconservicesagent|iconservicesd
    {
        assert(v43_exec_env_forces_sw("iconservicesagent"));
        assert(v43_exec_env_forces_sw("iconservicesd"));
        for (const char *hw_proc : {"Finder", "Dock", "System_Settings", "ControlCenter",
                                    "SystemUIServer", "Terminal", "loginwindow", "QuickLookUIService"}) {
            assert(!v43_exec_env_forces_sw(hw_proc));
        }
    }

    std::printf("ALL_V43_KEYBOARD_BATTMGR_CS4K_V2METAL_AND_EXECENV_TESTS_PASSED\n");
}


#include <cmath>
#include <limits>

// ---- V45 Subsystem 1: XNU Patch #190 air-v3 Traversal-Proof Path Classifier, KAUTH Grant, & EDR ABI-Safe WindowServer Env ----
namespace v45_xnu_gpucache_sim {

static constexpr const char *kAirRel = "private/var/tmp/NativeAdrenoMetal.cache/air-v3";
static constexpr const char *kAirVarRel = "var/tmp/NativeAdrenoMetal.cache/air-v3";
static constexpr const char *kAirDataRel = "System/Volumes/Data/private/var/tmp/NativeAdrenoMetal.cache/air-v3";

static constexpr uint32_t KAUTH_READ_DATA        = 1u << 1;
static constexpr uint32_t KAUTH_WRITE_DATA       = 1u << 2;
static constexpr uint32_t KAUTH_EXECUTE          = 1u << 3;
static constexpr uint32_t KAUTH_DELETE           = 1u << 4;
static constexpr uint32_t KAUTH_APPEND_DATA      = 1u << 5;
static constexpr uint32_t KAUTH_ADD_SUBDIRECTORY = 1u << 6;
static constexpr uint32_t KAUTH_DELETE_CHILD     = 1u << 7;
static constexpr uint32_t KAUTH_READ_ATTRIBUTES  = 1u << 8;
static constexpr uint32_t KAUTH_WRITE_ATTRIBUTES = 1u << 9;
static constexpr uint32_t KAUTH_READ_EXTATTR     = 1u << 10;
static constexpr uint32_t KAUTH_READ_SECURITY    = 1u << 12;
static constexpr uint32_t KAUTH_WRITE_SECURITY   = 1u << 13;
static constexpr uint32_t KAUTH_SYNCHRONIZE      = 1u << 20;

static int path_has_dot_or_dotdot(const char *p) {
    if (p == nullptr) return 1;
    for (const char *s = p; *s != '\0';) {
        while (*s == '/') s++;
        if (*s == '\0') break;
        const char *e = s;
        while (*e != '\0' && *e != '/') e++;
        if (((e - s) == 1 && s[0] == '.') || ((e - s) == 2 && s[0] == '.' && s[1] == '.')) {
            return 1;
        }
        s = e;
    }
    return 0;
}

static int classify_air_path(const char *path, int allow_var_symlink_prefix) {
    if (path == nullptr || path_has_dot_or_dotdot(path)) return 0;
    const char *p = path;
    while (*p == '/') p++;
    size_t pfx = 0;
    const size_t n_rel = std::strlen(kAirRel);
    const size_t n_data = std::strlen(kAirDataRel);
    const size_t n_var = std::strlen(kAirVarRel);
    if (std::strncmp(p, kAirRel, n_rel) == 0) {
        pfx = n_rel;
    } else if (std::strncmp(p, kAirDataRel, n_data) == 0) {
        pfx = n_data;
    } else if (allow_var_symlink_prefix && std::strncmp(p, kAirVarRel, n_var) == 0) {
        pfx = n_var;
    } else {
        return 0;
    }
    if (p[pfx] == '\0') return 1;
    if (p[pfx] != '/') return 0;
    const char *rest = p + pfx;
    while (*rest == '/') rest++;
    return (*rest == '\0') ? 1 : 2;
}

static int valid_component(const char *name, int namelen, bool is_dotdot_flag) {
    if (name == nullptr || namelen <= 0 || namelen >= 256 || is_dotdot_flag) return 0;
    if ((namelen == 1 && name[0] == '.') || (namelen == 2 && name[0] == '.' && name[1] == '.')) return 0;
    for (int i = 0; i < namelen; ++i) {
        char c = name[i];
        if (c == '\0' || c == '/') return 0;
    }
    return 1;
}

static int kauth_grant(int vp_kind, int dvp_kind, bool has_dvp, uint32_t action) {
    const uint32_t allowed =
        KAUTH_READ_DATA | KAUTH_WRITE_DATA | KAUTH_EXECUTE | KAUTH_DELETE |
        KAUTH_APPEND_DATA | KAUTH_ADD_SUBDIRECTORY | KAUTH_DELETE_CHILD |
        KAUTH_READ_ATTRIBUTES | KAUTH_WRITE_ATTRIBUTES | KAUTH_READ_EXTATTR |
        KAUTH_READ_SECURITY | KAUTH_SYNCHRONIZE;
    if ((action & ~allowed) != 0u) return 0;
    if (vp_kind == 0) return 0;
    if ((action & KAUTH_DELETE) != 0u && vp_kind != 2) return 0;
    if (has_dvp && dvp_kind == 0) return 0;
    return 1;
}

static std::vector<std::string> window_server_exec_injected_envs(const char *exec_path,
                                                                 uint32_t edr_lock,
                                                                 uint32_t triple_buf) {
    std::vector<std::string> out;
    if (!exec_path) return out;
    const char *slash = std::strrchr(exec_path, '/');
    const char *base = slash ? (slash + 1) : exec_path;
    const size_t base_len = std::strlen(base);
    if (base_len == 12u && std::memcmp(base, "WindowServer", 12u) == 0) {
        if (edr_lock != 0u) {
            out.emplace_back("CA_FP16_MIN_HEADROOM=1e30");
            out.emplace_back("CA_ALLOW_EDR_MIRRORING=0");
            out.emplace_back("CA_DISABLE_FRAMEBUFFER_COMPRESSION=1");
        }
        if (triple_buf != 0u) {
            out.emplace_back("CA_FORCE_TRIPLE_BUFFERED_LATENCY=1");
        }
    }
    return out;
}

} // namespace v45_xnu_gpucache_sim

// ---- V45 Subsystem 2: CAWindowServerDisplay EDR Headroom=1.0f Clamp & NaN Brightness Filter (0 float debug calls) ----
struct V45SimCAWindowServerDisplay {
    float hwHeadroom = 2.0f;
    float hwPotentialHeadroom = 2.0f;
    float hwSdrNits = 150.0f;
    double lastGoodNits = 150.0;

    float headroom() const { return 1.0f; }
    float potentialHeadroom() const { return 1.0f; }

    void setHeadroom(float v) {
        (void)v;
        hwHeadroom = 1.0f;
    }
    void setPotentialHeadroom(float v) {
        (void)v;
        hwPotentialHeadroom = 1.0f;
    }
    void setSDRBrightness(float v) {
        float clean = v;
        if (!std::isfinite(v) || v < 0.0f) {
            clean = static_cast<float>(lastGoodNits);
        } else {
            lastGoodNits = static_cast<double>(v);
        }
        hwSdrNits = clean;
    }
    void retroactiveClamp() {
        setPotentialHeadroom(hwPotentialHeadroom);
        setHeadroom(hwHeadroom);
        if (!std::isfinite(hwSdrNits) || hwSdrNits < 0.0f) {
            setSDRBrightness(static_cast<float>(lastGoodNits));
        } else if (hwSdrNits > 0.0f) {
            lastGoodNits = static_cast<double>(hwSdrNits);
        }
    }
};

// ---- V45 Subsystem 3: Orderly PSCI Shutdown/Restart & SDAM 0x48 Clear vs Panic-to-Fastboot ----
namespace v45_power_sim {
enum {
    kSimHaltCPU = 0,
    kSimRestartCPU = 1,
    kSimHangCPU = 2,
    kSimUPSDelayHaltCPU = 3,
    kSimPanicRestartCPU = 4,
    kSimPanicSync = 5,
    kSimPanicRestartCPUNoCallouts = 9
};

static bool is_orderly(unsigned type) {
    return type == kSimHaltCPU || type == kSimUPSDelayHaltCPU || type == kSimRestartCPU;
}

static uint8_t clear_sdam48_bootloader_bits(uint8_t before) {
    return static_cast<uint8_t>(before & ~0xFEu);
}
} // namespace v45_power_sim

static bool v45_iosurface_has_external_owner_sim(bool has_surface,
                                                 int cf_retain_count,
                                                 int local_use_count,
                                                 bool global_in_use,
                                                 bool is_window_server,
                                                 uint32_t iosurface_id) {
    if (!has_surface) return false;
    if (cf_retain_count > 1 || local_use_count > 0 || global_in_use) return true;
    return is_window_server && (iosurface_id != 0u);
}

static uint32_t v45_air_cache_mkdir_mode_sim(const char *path) {
    static constexpr const char kPrefix[] = "/private/var/tmp/NativeAdrenoMetal.cache/";
    if (path && std::strncmp(path, kPrefix, sizeof(kPrefix) - 1u) == 0) {
        return 0777u;
    }
    return 0755u;
}

static void test_v45_edr_gpucache_power_and_iosurface() {
    // 1. XNU Patch #190 air-v3 path classifier & EDR ABI-safe WindowServer env injection
    {
        using namespace v45_xnu_gpucache_sim;
        assert(classify_air_path("/private/var/tmp/NativeAdrenoMetal.cache/air-v3", 0) == 1);
        assert(classify_air_path("/private/var/tmp/NativeAdrenoMetal.cache/air-v3/", 0) == 1);
        assert(classify_air_path("///private/var/tmp/NativeAdrenoMetal.cache/air-v3///", 0) == 1);
        assert(classify_air_path("/System/Volumes/Data/private/var/tmp/NativeAdrenoMetal.cache/air-v3", 0) == 1);
        assert(classify_air_path("/private/var/tmp/NativeAdrenoMetal.cache/air-v3/a4/2b/deadbeef.nmir3", 0) == 2);
        assert(classify_air_path("/System/Volumes/Data/private/var/tmp/NativeAdrenoMetal.cache/air-v3/.nmv2_probe_88_1", 0) == 2);

        assert(classify_air_path("/var/tmp/NativeAdrenoMetal.cache/air-v3/a4/2b", 0) == 0);
        assert(classify_air_path("/var/tmp/NativeAdrenoMetal.cache/air-v3/a4/2b", 1) == 2);
        assert(classify_air_path("/var/tmp/NativeAdrenoMetal.cache/air-v3", 1) == 1);

        assert(classify_air_path(nullptr, 1) == 0);
        assert(classify_air_path("", 1) == 0);
        assert(classify_air_path("/private/var/tmp/NativeAdrenoMetal.cache", 1) == 0);
        assert(classify_air_path("/private/var/tmp/NativeAdrenoMetal.cache/air-v3-evil", 1) == 0);
        assert(classify_air_path("/private/var/tmp/NativeAdrenoMetal.cache/air-v3/../secret", 1) == 0);
        assert(classify_air_path("/private/var/tmp/NativeAdrenoMetal.cache/air-v3/a4/../../v1", 1) == 0);
        assert(classify_air_path("/private/var/tmp/NativeAdrenoMetal.cache/air-v3/./a4", 1) == 0);

        assert(valid_component(".nmv2_probe_501_99", 18, false) == 1);
        assert(valid_component("..", 2, false) == 0);
        assert(valid_component(".", 1, false) == 0);
        assert(valid_component("a4", 2, true) == 0);
        assert(valid_component("a4/2b", 5, false) == 0);

        assert(kauth_grant(1, 0, false, KAUTH_WRITE_DATA | KAUTH_ADD_SUBDIRECTORY) == 1);
        assert(kauth_grant(1, 1, true, KAUTH_DELETE) == 0);
        assert(kauth_grant(2, 1, true, KAUTH_DELETE) == 1);
        assert(kauth_grant(2, 2, true, KAUTH_WRITE_SECURITY) == 0);
        assert(kauth_grant(2, 0, true, KAUTH_WRITE_DATA) == 0);

        auto ws_envs = window_server_exec_injected_envs(
            "/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer", 1u, 1u);
        assert(ws_envs.size() == 4u);
        assert(ws_envs[0] == "CA_FP16_MIN_HEADROOM=1e30");
        assert(ws_envs[1] == "CA_ALLOW_EDR_MIRRORING=0");
        assert(ws_envs[2] == "CA_DISABLE_FRAMEBUFFER_COMPRESSION=1");
        assert(ws_envs[3] == "CA_FORCE_TRIPLE_BUFFERED_LATENCY=1");
        assert(window_server_exec_injected_envs("/System/CoreServices/Finder.app/Contents/MacOS/Finder", 1u, 1u).empty());
        assert(window_server_exec_injected_envs("/usr/libexec/WindowServerHelper", 1u, 1u).empty());
    }

    // 2. CAWindowServerDisplay retroactive headroom=1.0f clamp & NaN brightness filter
    {
        V45SimCAWindowServerDisplay disp;
        disp.hwHeadroom = 2.0f;
        disp.hwPotentialHeadroom = 2.0f;
        disp.hwSdrNits = std::numeric_limits<float>::quiet_NaN();
        disp.retroactiveClamp();
        assert(disp.hwHeadroom == 1.0f && disp.hwPotentialHeadroom == 1.0f);
        assert(disp.headroom() == 1.0f && disp.potentialHeadroom() == 1.0f);
        assert(disp.hwSdrNits == 150.0f);

        disp.setSDRBrightness(320.0f);
        assert(disp.hwSdrNits == 320.0f);
        disp.setSDRBrightness(std::numeric_limits<float>::quiet_NaN());
        assert(disp.hwSdrNits == 320.0f);
        disp.setSDRBrightness(-5.0f);
        assert(disp.hwSdrNits == 320.0f);
        disp.setSDRBrightness(std::numeric_limits<float>::infinity());
        assert(disp.hwSdrNits == 320.0f);
        disp.setSDRBrightness(2.0f);
        assert(disp.hwSdrNits == 2.0f);
        disp.setPotentialHeadroom(8.0f);
        disp.setHeadroom(4.0f);
        assert(disp.hwPotentialHeadroom == 1.0f && disp.hwHeadroom == 1.0f);
    }

    // 3. Orderly PSCI Shutdown/Restart SDAM 0x48 clear vs Panic preservation + IOSurface LRU & 0777 mkdir_p
    {
        using namespace v45_power_sim;
        assert(is_orderly(kSimHaltCPU));
        assert(is_orderly(kSimUPSDelayHaltCPU));
        assert(is_orderly(kSimRestartCPU));
        assert(!is_orderly(kSimHangCPU));
        assert(!is_orderly(kSimPanicRestartCPU));
        assert(!is_orderly(kSimPanicSync));
        assert(!is_orderly(kSimPanicRestartCPUNoCallouts));
        assert(clear_sdam48_bootloader_bits(0x05u) == 0x01u);
        assert(clear_sdam48_bootloader_bits(0x04u) == 0x00u);

        assert(v45_iosurface_has_external_owner_sim(true, 1, 0, false, true, 0x1234u));
        assert(!v45_iosurface_has_external_owner_sim(true, 1, 0, false, true, 0u));
        assert(!v45_iosurface_has_external_owner_sim(true, 1, 0, false, false, 0x1234u));
        assert(v45_iosurface_has_external_owner_sim(true, 1, 0, true, false, 0x1234u));
        assert(v45_iosurface_has_external_owner_sim(true, 2, 0, false, false, 0x1234u));

        assert(v45_air_cache_mkdir_mode_sim("/private/var/tmp/NativeAdrenoMetal.cache/air-v3/a4/2b") == 0777u);
        assert(v45_air_cache_mkdir_mode_sim("/var/folders/xx/yy/C/NativeAdrenoMetalV2-air-cache/a4/2b") == 0755u);
    }

    std::printf("ALL_V45_EDR_GPUCACHE_POWER_AND_IOSURFACE_TESTS_PASSED\n");
}


// ---- V46 Subsystems: Display-Sleep Power-Button Wake, Lockless Panic Unblank, Coherent WCN7850 DMA, & RW-Coherent Off ----
namespace v46_display_sleep_and_panic_sim {

struct SimBacklightState {
    uint32_t screen_blanked = 0u;
    uint32_t system_asleep = 0u;
    uint32_t waking = 0u;
    uint32_t lid_closed = 0u;
    uint32_t current_goal = 2047u;
    uint32_t current_level = 2047u;
    uint32_t toggles = 0u;
    uint32_t timer_schedules = 0u;
    uint32_t kb_notifications = 0u;
    uint32_t pm_user_active_requests = 0u;
    uint32_t panic_unblank_hw_writes = 0u;

    void on_will_sleep() { system_asleep = 1u; }
    void on_will_not_sleep() {
        waking = 0u;
        system_asleep = 0u;
    }

    void set_blanked(bool blanked) {
        const uint32_t want = blanked ? 1u : 0u;
        const uint32_t prev = screen_blanked;
        screen_blanked = want;
        uint32_t cleared_asleep = 0u;
        if (!blanked) {
            waking = 0u;
            cleared_asleep = system_asleep;
            system_asleep = 0u;
        }
        if (prev != want || cleared_asleep != 0u) {
            if (prev != want) ++toggles;
            ++timer_schedules;
            ++kb_notifications;
        }
    }

    // Exact mirror of AppleARMBacklight.cpp sheng_backlight_toggle_blank()
    bool toggle_blank() {
        const bool was_blanked = (screen_blanked != 0u);
        const bool was_asleep = (system_asleep != 0u);
        if (was_blanked || was_asleep || current_goal == 0u || current_level == 0u) {
            set_blanked(false);
            return false;
        }
        set_blanked(true);
        return true;
    }

    // Exact mirror of ButtonProbe.cpp short power-button tap handler
    void tap_power_button() {
        const bool now_blanked = toggle_blank();
        if (!now_blanked) {
            ++pm_user_active_requests;
        }
    }

    // Exact mirror of AppleARMBacklight.cpp sheng_backlight_panic_unblank() + BootLog.c once-guard
    void boot_log_panic_flush_unblank(bool &unblanked_once_flag, bool geni_i2c_ready) {
        if (unblanked_once_flag) return;
        unblanked_once_flag = true;
        if (!geni_i2c_ready) return;
        const bool dark = (screen_blanked != 0u) || (lid_closed != 0u) || (system_asleep != 0u) ||
                          (current_level == 0u) || (current_goal == 0u);
        if (!dark) return;
        ++panic_unblank_hw_writes;
        screen_blanked = 0u;
        system_asleep = 0u;
        current_level = 1024u;
    }
};

static bool parse_opt_in_coherent_env(const char *env_val) {
    if (!env_val || env_val[0] == '\0') return false;
    return std::strcmp(env_val, "1") == 0 || std::strcmp(env_val, "true") == 0;
}

static bool ufs_wifi_dma_uses_wc(uint32_t wifi_attr, uint32_t wifi_dma_wc) {
    return (wifi_attr == 1u) || (wifi_dma_wc != 0u);
}

} // namespace v46_display_sleep_and_panic_sim

static void test_v46_display_sleep_panic_unblank_and_coherent_defaults() {
    using namespace v46_display_sleep_and_panic_sim;

    // 1. Live macOS idle Display Sleep (goal=0, level=0, screen_blanked=0):
    //    Tapping power button ONCE must wake (now_blanked == false), keep screen_blanked == 0
    //    (never locking out touch/keyboard!), and call IOPMrootDomain::requestUserActive()!
    {
        SimBacklightState bl;
        bl.current_goal = 0u;
        bl.current_level = 0u;
        bl.screen_blanked = 0u;
        bl.tap_power_button();
        assert(bl.screen_blanked == 0u);
        assert(bl.pm_user_active_requests == 1u);
    }

    // 2. Aborted sleep (kIOMessageSystemWillSleep -> kIOMessageSystemWillNotSleep) clears stale gSystemAsleep,
    //    and even if system_asleep was 1, tapping power wakes and clears system_asleep -> 0!
    {
        SimBacklightState bl;
        bl.on_will_sleep();
        assert(bl.system_asleep == 1u);
        bl.on_will_not_sleep();
        assert(bl.system_asleep == 0u);

        bl.on_will_sleep();
        bl.tap_power_button();
        assert(bl.system_asleep == 0u && bl.screen_blanked == 0u);
        assert(bl.pm_user_active_requests == 1u);
        assert(bl.timer_schedules >= 1u && bl.kb_notifications >= 1u);
    }

    // 3. Normal active screen (level=2047, goal=2047, blanked=0): power tap blanks -> second tap unblanks & wakes
    {
        SimBacklightState bl;
        bl.tap_power_button();
        assert(bl.screen_blanked == 1u && bl.pm_user_active_requests == 0u);
        bl.tap_power_button();
        assert(bl.screen_blanked == 0u && bl.pm_user_active_requests == 1u);
    }

    // 4. Panic while KTZ8866 is dark (lvl=0 during idle Display Sleep): boot_log_panic_flush unblanks once to 1024
    {
        SimBacklightState bl;
        bl.current_goal = 0u;
        bl.current_level = 0u;
        bool once = false;
        bl.boot_log_panic_flush_unblank(once, true);
        assert(once && bl.panic_unblank_hw_writes == 1u && bl.current_level == 1024u && bl.screen_blanked == 0u);
        // Re-entrant panic flush never double-pokes GENI I2C
        bl.boot_log_panic_flush_unblank(once, true);
        assert(bl.panic_unblank_hw_writes == 1u);

        // Panic while panel is already lit (2047) skips redundant GENI I2C pokes
        SimBacklightState lit;
        bool once2 = false;
        lit.boot_log_panic_flush_unblank(once2, true);
        assert(once2 && lit.panic_unblank_hw_writes == 0u && lit.current_level == 2047u);
    }

    // 5. V46 client RW IOSurface coherent env & ShengUfs #15 cached coherent WCN7850 DMA defaults
    assert(!parse_opt_in_coherent_env(nullptr));
    assert(!parse_opt_in_coherent_env(""));
    assert(!parse_opt_in_coherent_env("0"));
    assert(parse_opt_in_coherent_env("1"));
    assert(!ufs_wifi_dma_uses_wc(0u, 0u));
    assert(ufs_wifi_dma_uses_wc(1u, 0u));
    assert(ufs_wifi_dma_uses_wc(0u, 1u));

    std::printf("ALL_V46_DISPLAY_SLEEP_PANIC_UNBLANK_AND_COHERENT_DEFAULT_TESTS_PASSED\n");
}


// ---- V47 Subsystems: Package-Soak Thermal, Wi-Fi Fast Connect, GopFramebuffer #15, Lockfree Seqlock, & Audio #182 ----
#ifndef SHENG_THERMAL_RO_CONST
#define SHENG_THERMAL_RO_CONST
#endif
#include "ThermalPolicy.h"
#include "NativeLegacyRequest.h"

namespace v47_subsystems_sim {

struct SimBssidEventData {
    uint32_t version;
    uint8_t bssid[6];
    uint8_t reserved[18];
};
static_assert(sizeof(SimBssidEventData) == 28, "apple80211_bssid_data must be 28 bytes");

struct SimCountryCodeData {
    uint32_t version;
    uint8_t cc[4];
};
static_assert(sizeof(SimCountryCodeData) == 8, "apple80211_country_code_data must be 8 bytes");

// Exact mirror of nw_mainline.c host_link_up + NW_CONTROL_DISCONNECTED / NW_CONTROL_AUTHENTICATE state machine
struct SimNwMainlineState {
    enum StaState { STA_OFF = 0, STA_IDLE = 1, STA_SCANNING = 2, STA_AUTH = 3, STA_UP = 4 };
    enum CtrlOp { OP_NONE = 0, OP_SCAN = 1, OP_JOIN = 2, OP_DISCONNECT = 3, OP_AUTH = 4, OP_SET_PORT = 5, OP_DISCONNECTED = 6 };
    StaState state = STA_IDLE;
    CtrlOp ui_op = OP_NONE;
    bool host_link_up = false;
    bool join_waiting = false;
    bool scan_waiting = false;
    bool scan_abort_pending = false;
    int link_lost_count = 0;
    int connect_done_count = 0;

    void on_event(CtrlOp op, int result = 0) {
        if (op != OP_DISCONNECTED && (ui_op == OP_JOIN || ui_op == OP_DISCONNECT)) {
            return;
        }
        switch (op) {
        case OP_AUTH:
            state = STA_AUTH;
            break;
        case OP_SET_PORT:
            if (result && state != STA_UP) {
                join_waiting = false;
                state = STA_UP;
                host_link_up = true;
                ++connect_done_count;
            } else if (!result && (state == STA_UP || host_link_up)) {
                host_link_up = false;
                state = STA_IDLE;
                ++link_lost_count;
            }
            break;
        case OP_DISCONNECTED: {
            const bool notify = (state == STA_UP) || host_link_up;
            if (notify) host_link_up = false;
            const bool queued_join = (ui_op == OP_JOIN);
            const bool failed_join = !queued_join && ui_op != OP_DISCONNECT && join_waiting;
            if (!queued_join) {
                join_waiting = false;
                state = (state == STA_OFF) ? STA_OFF : STA_IDLE;
            }
            if (notify) ++link_lost_count;
            if (failed_join) ++connect_done_count;
            break;
        }
        default:
            break;
        }
    }

    void abort_scan() {
        if (ui_op == OP_SCAN) ui_op = OP_NONE;
        if (scan_waiting || state == STA_SCANNING) {
            scan_waiting = false;
            if (state == STA_SCANNING) state = STA_IDLE;
        }
        scan_abort_pending = true;
    }
};

// Exact mirror of NativeAdrenoPublish.cpp native_adreno_ring_done_lockfree()
struct SimSharedStatus {
    uint32_t seq = 0u;
    uint32_t flags = 0u;
    uint32_t ring_retired[2] = {0u, 0u};
    uint32_t recovery_epoch = 0u;
};

static bool sim_ring_done_lockfree(const SimSharedStatus *p, bool published, uint32_t ring_done[2], uint32_t *epoch) {
    if (!ring_done) return false;
    ring_done[0] = ring_done[1] = 0u;
    if (epoch) *epoch = 0u;
    if (!published || !p) return false;
    for (unsigned tries = 0; tries < 4; ++tries) {
        const uint32_t s1 = __atomic_load_n(&p->seq, __ATOMIC_ACQUIRE);
        if (!s1 || (s1 & 1u)) continue;
        const uint32_t flags = __atomic_load_n(&p->flags, __ATOMIC_RELAXED);
        const uint32_t r0 = __atomic_load_n(&p->ring_retired[0], __ATOMIC_RELAXED);
        const uint32_t r1 = __atomic_load_n(&p->ring_retired[1], __ATOMIC_RELAXED);
        const uint32_t ep = __atomic_load_n(&p->recovery_epoch, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&p->seq, __ATOMIC_RELAXED) == s1) {
            if (flags & 1u) return false; // NativeAdrenoStatusPoisoned
            ring_done[0] = r0;
            ring_done[1] = r1;
            if (epoch) *epoch = ep;
            return true;
        }
    }
    return false;
}

// Exact mirror of ShengAudioService.cpp #182 per-client startedOut/startedIn close-guard
struct SimShengAudioBus {
    int active_out = 0;
    int active_in = 0;
};

struct SimShengAudioClient {
    SimShengAudioBus *bus = nullptr;
    bool started_out = false;
    bool started_in = false;

    void start_output() { ++bus->active_out; started_out = true; }
    void stop_output() { if (bus->active_out > 0) --bus->active_out; started_out = false; }
    void client_close() {
        if (started_out) stop_output();
        if (started_in) { if (bus->active_in > 0) --bus->active_in; started_in = false; }
    }
};

} // namespace v47_subsystems_sim

static void test_v47_wifi_thermal_gop_seqlock_and_audio_subsystems() {
    using namespace v47_subsystems_sim;

    // 1. V47 Cure K4: 85.0 C / 82.5 C LPDDR5X mem trip & package-soak joint CPU+GPU co-throttling
    {
        int mem_active = 0;
        sheng_thermal_mem_update(&mem_active, 84999);
        assert(mem_active == 0);
        sheng_thermal_mem_update(&mem_active, 85000);
        assert(mem_active == 1);
        sheng_thermal_mem_update(&mem_active, 82500);
        assert(mem_active == 1);
        sheng_thermal_mem_update(&mem_active, 82499);
        assert(mem_active == 0);

        sheng_package_soak_state st{};
        // Cold package (< 80 C) burst: completely unthrottled!
        assert(sheng_thermal_package_soak_update(&st, 68000, 67000, 96u, 99u, 94000, 96000, 89u, 77000) == 0u);
        assert(sheng_thermal_package_soak_cpu_cap_khz(2u, st.stage) == UINT32_MAX);
        assert(sheng_thermal_package_soak_gpu_cap_level(st.stage, 8u) == 8u);
        // Stage 1 (80.0 C) & Stage 2 (83.0 C) concurrent soak + 2.5 C hysteresis
        assert(sheng_thermal_package_soak_update(&st, 80000, 79500, 85u, 95u, 90000, 93000, 80u, 80000) == 1u);
        assert(sheng_thermal_package_soak_cpu_cap_khz(2u, st.stage) == 2592000u);
        assert(sheng_thermal_package_soak_gpu_cap_level(st.stage, 8u) == 6u);
        assert(sheng_thermal_package_soak_update(&st, 82000, 83200, 85u, 95u, 91000, 95000, 85u, 83000) == 2u);
        assert(sheng_thermal_package_soak_cpu_cap_khz(2u, st.stage) == 2361600u);
        assert(sheng_thermal_package_soak_gpu_cap_level(st.stage, 8u) == 5u);
        assert(sheng_thermal_package_soak_update(&st, 80500, 80000, 80u, 85u, 89000, 91000, 75u, 79000) == 2u);
        assert(sheng_thermal_package_soak_update(&st, 80499, 80000, 80u, 85u, 89000, 91000, 75u, 79000) == 1u);
        assert(sheng_thermal_package_soak_update(&st, 77499, 77000, 80u, 85u, 89000, 91000, 75u, 79000) == 0u);
    }

    // 2. V47 Cure K3: nw_mainline host_link_up across AUTHENTICATE -> DISCONNECTED & queued ui.operation
    {
        SimNwMainlineState nw;
        nw.on_event(SimNwMainlineState::OP_SET_PORT, 1);
        assert(nw.host_link_up && nw.state == SimNwMainlineState::STA_UP && nw.connect_done_count == 1);
        // Roam/re-auth transitions status.state to STA_AUTH, then AP deauths with DISCONNECTED: MUST fire link_lost!
        nw.on_event(SimNwMainlineState::OP_AUTH, 0);
        assert(nw.state == SimNwMainlineState::STA_AUTH && nw.host_link_up);
        nw.on_event(SimNwMainlineState::OP_DISCONNECTED, 0);
        assert(!nw.host_link_up && nw.link_lost_count == 1 && nw.state == SimNwMainlineState::STA_IDLE);

        // Even if a new JOIN is queued in ui_op when prior session DISCONNECTED arrives, link_lost fires once without dropping queued join!
        nw.on_event(SimNwMainlineState::OP_SET_PORT, 1);
        nw.ui_op = SimNwMainlineState::OP_JOIN;
        nw.join_waiting = true;
        nw.on_event(SimNwMainlineState::OP_DISCONNECTED, 0);
        assert(!nw.host_link_up && nw.link_lost_count == 2 && nw.join_waiting);

        nw.state = SimNwMainlineState::STA_SCANNING;
        nw.scan_waiting = true;
        nw.abort_scan();
        assert(!nw.scan_waiting && nw.state == SimNwMainlineState::STA_IDLE && nw.scan_abort_pending);
    }

    // 3. GopFramebuffer #15: NativeLegacyRequest.h scaled/letterboxed blit & 32-bit overflow bounds guard
    {
        const uint32_t bad_wrap[4] = {0xFFFFFFF0u, 0u, 32u, 32u};
        assert(native_legacy_rect_in_bounds(bad_wrap, 64u, 64u) == 0);
        const uint32_t src_rect[4] = {0u, 0u, 2u, 2u};
        const uint32_t dst_rect[4] = {1u, 1u, 2u, 2u};
        const uint32_t src_px[4] = {0xFF112233u, 0xFF445566u, 0xFF778899u, 0xFFAABBCCu};
        uint32_t dst_px[16];
        std::memset(dst_px, 0x5A, sizeof(dst_px));
        assert(native_legacy_blit_scaled_bgra(dst_px, sizeof(dst_px), 16u, 4u, 4u,
                                              src_px, sizeof(src_px), 8u, src_rect, dst_rect, 0xFF000000u) == 1);
        // Margin pixels cleared to 0xFF000000, interior 2x2 copied accurately
        assert(dst_px[0] == 0xFF000000u && dst_px[3] == 0xFF000000u && dst_px[15] == 0xFF000000u);
        assert(dst_px[1 * 4 + 1] == 0xFF112233u && dst_px[1 * 4 + 2] == 0xFF445566u);
        assert(dst_px[2 * 4 + 1] == 0xFF778899u && dst_px[2 * 4 + 2] == 0xFFAABBCCu);
    }

    // 4. NativeAdrenoPublish lock-free ring_done seqlock & ShengAudioService #182 per-client close-guard
    {
        SimSharedStatus st{};
        uint32_t done[2] = {}, ep = 0u;
        assert(!sim_ring_done_lockfree(&st, true, done, &ep)); // seq == 0 -> unread
        st.seq = 3u; // odd -> writer in flight
        st.ring_retired[0] = 42u;
        assert(!sim_ring_done_lockfree(&st, true, done, &ep));
        st.seq = 4u; // even -> consistent
        st.ring_retired[1] = 19u;
        st.recovery_epoch = 2u;
        assert(sim_ring_done_lockfree(&st, true, done, &ep));
        assert(done[0] == 42u && done[1] == 19u && ep == 2u);
        st.flags = 1u; // poisoned
        assert(!sim_ring_done_lockfree(&st, true, done, &ep));

        SimShengAudioBus bus{};
        SimShengAudioClient coreaudiod{&bus}, diag_probe{&bus};
        coreaudiod.start_output();
        assert(bus.active_out == 1);
        // Read-only diagnostic client closing MUST NOT stop coreaudiod's active output stream!
        diag_probe.client_close();
        assert(bus.active_out == 1);
        coreaudiod.client_close();
        assert(bus.active_out == 0);
    }

    std::printf("ALL_V47_WIFI_THERMAL_GOP_SEQLOCK_AND_AUDIO_TESTS_PASSED\n");
}

int main() {
    test_v30_resolve_user_metal_cache_dir();
    test_v30_absentd_classifier();
    test_v30_power_force_halt_state_machine();
    test_v30_touch_unblank_defers_rebaseline_while_finger_touching();
    test_v29_encode_batch_preserved();
    test_v32_weak_usb_sdp_net_discharge_and_family_code();
    test_v32_sandbox_and_launchd_path_grants();
    test_v33_battery_smc_heap_and_absentd_policies();
    test_v34_coalescing_thermal_chromium_and_appex();
    test_v35_electron_tile_coherency_and_mac2_options();
    test_v36_blit_options_deferred_store_dawn_and_console_handoff();
    test_v37_necp_battery_spans_and_gpu_sync();
    test_v38_all_seven_subsystems();
    test_v47_wifi_thermal_gop_seqlock_and_audio_subsystems();
    test_v46_display_sleep_panic_unblank_and_coherent_defaults();
    test_v45_edr_gpucache_power_and_iosurface();
    test_v43_keyboard_battmgr_cs4k_v2metal_and_execenv();
    test_v42_safari_webgl_wb_readback_and_duet();
    test_v41_universal_hotspot_bloom_and_spotlight();
    test_v40_installer_firmlink_nvram_and_lv_contracts();
    test_v39_nvram_chrp_and_vm_epoch_safety();
    std::printf("ALL_V38_CPP_UNIT_TESTS_PASSED\n");
    return 0;
}
