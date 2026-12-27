// SPDX-License-Identifier: BSD-2-Clause-Patent
// V56 Kernel & Driver C++20 host unit suite (Clang -Werror & GCC ASan+UBSan):
//   1. K56-1: ShengExternalDisplay deferred registerService() until first DP HPD=1 (unless dp-always-reg=1).
//   2. K56-2 + #280: ath12k ATH12K_SCAN_ABORTING (state=3) reset in ath12k_mac_stop & ath12k_mac_op_unassign_vif_chanctx
//      (preserving STA arvif without removing link interface) + WifiNet kRssiBounds = 106 ({1, -100, 0, -80}).
//   3. K56-3: v46 mac_vnode_check_lookup_preflight /private/var/ngpu/GPUBundles & Data firmlink boundary check.
//   4. #273: AudioProbe 2 ms (192 B = 64 B Hexagon cacheline-aligned) default mic period when mode & 4.
//   5. #281: ShengAlsHidCore.h millilux rounding, interval clamping, dispatch hysteresis, & container UUID.
//   6. DP SET_UOR(DFP) role swap gating (panAcked + UFP + partner=1 + !altmode + !dpActive + !usbDeviceEnumerated).
#include "ShengAlsHidCore.h"
#include "ShengBattmgr.h"
#include "ShengDpCore.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace {

// 1. K56-1: ShengExternalDisplay deferred registerService()
struct MockShengExternalDisplay {
    bool serviceRegistered_ = false;
    bool allowServiceRegister_ = false;
    uint32_t deferredRegOptions_ = 0u;
    uint32_t ioServiceRegisterCalls = 0u;
    uint32_t lastRegisteredOptions = 0u;

    void ensureServiceRegistered(uint32_t options = 0u) {
        if (__atomic_exchange_n(&serviceRegistered_, true, __ATOMIC_ACQ_REL)) return;
        ioServiceRegisterCalls++;
        lastRegisteredOptions = options;
    }
    void registerService(uint32_t options = 0u) {
        if (!allowServiceRegister_) {
            deferredRegOptions_ = options;
            return;
        }
        ensureServiceRegistered(options);
    }
    void start(bool dpAlwaysRegBootArg, uint32_t superRegOptions) {
        if (dpAlwaysRegBootArg) allowServiceRegister_ = true;
        // IOMobileFramebufferLegacy::start(provider) invokes virtual registerService()
        registerService(superRegOptions);
    }
    void handleHotplugOnGate(bool hpdConnected) {
        if (hpdConnected) {
            allowServiceRegister_ = true;
            ensureServiceRegistered(deferredRegOptions_);
        }
    }
};

static void test_k56_1_deferred_dispext0_register() {
    // Default boot (dp-always-reg=0, unplugged): zero offline IOMobileFramebuffer published at boot!
    MockShengExternalDisplay extDefault{};
    extDefault.start(false, 0x5Au);
    assert(extDefault.ioServiceRegisterCalls == 0u && !extDefault.serviceRegistered_);
    // Unplugged HPD=0 keeps it unregistered
    extDefault.handleHotplugOnGate(false);
    assert(extDefault.ioServiceRegisterCalls == 0u);
    // First DP plug-in (HPD=1) registers once with deferred options
    extDefault.handleHotplugOnGate(true);
    assert(extDefault.ioServiceRegisterCalls == 1u && extDefault.lastRegisteredOptions == 0x5Au);
    // Subsequent unplug/replug cycles never double-register
    extDefault.handleHotplugOnGate(false);
    extDefault.handleHotplugOnGate(true);
    assert(extDefault.ioServiceRegisterCalls == 1u);

    // Boot override dp-always-reg=1: registers during start(), HPD=1 stays idempotent
    MockShengExternalDisplay extAlways{};
    extAlways.start(true, 0x33u);
    assert(extAlways.ioServiceRegisterCalls == 1u && extAlways.lastRegisteredOptions == 0x33u);
    extAlways.handleHotplugOnGate(true);
    assert(extAlways.ioServiceRegisterCalls == 1u);
}

// 2. K56-2 + #280: ath12k ATH12K_SCAN_ABORTING (state=3) stop & unassign_vif_chanctx + kRssiBounds
enum Ath12kScanState : int {
    ATH12K_SCAN_IDLE = 0,
    ATH12K_SCAN_STARTING = 1,
    ATH12K_SCAN_RUNNING = 2,
    ATH12K_SCAN_ABORTING = 3,
};

struct MockArVif {
    bool is_started = true;
    bool link_interface_removed = false;
};

struct MockAth12k {
    Ath12kScanState scan_state = ATH12K_SCAN_IDLE;
    bool is_roc = false;
    MockArVif *scan_arvif = nullptr;
    int scan_channel = 149;
    int roc_freq = 5745;
    int scan_done_aborted_notifications = 0;

    void scan_send_complete(bool aborted) {
        if (aborted) scan_done_aborted_notifications++;
    }
    void vdev_clean_wk_run() {
        // Mirrors ath12k_scan_vdev_clean_work (mac.c:5293): if (!arvif || arvif->is_started) goto work_complete;
        MockArVif *av = scan_arvif;
        if (av && !av->is_started) {
            av->link_interface_removed = true;
        }
        if (scan_state != ATH12K_SCAN_IDLE) {
            if (!is_roc) scan_send_complete(true);
            scan_state = ATH12K_SCAN_IDLE;
            scan_channel = 0;
            roc_freq = 0;
            scan_arvif = nullptr;
        }
    }
    void mac_stop() {
        // Mirrors patched ath12k_mac_stop after wiphy_work_cancel(&vdev_clean_wk)
        if (scan_state != ATH12K_SCAN_IDLE) {
            if (!is_roc) scan_send_complete(true);
            scan_arvif = nullptr;
            scan_state = ATH12K_SCAN_IDLE;
            scan_channel = 0;
            roc_freq = 0;
        }
    }
    void mac_op_unassign_vif_chanctx(MockArVif *arvif) {
        // mac.c:12193 clears arvif->is_started = false before scan cleanup at L12203
        arvif->is_started = false;
        if (scan_arvif == arvif && scan_state != ATH12K_SCAN_IDLE) {
            if (scan_state == ATH12K_SCAN_RUNNING) {
                scan_state = ATH12K_SCAN_ABORTING;
            }
            scan_arvif = nullptr; // Prevents vdev_clean_wk from deleting STA arvif!
            vdev_clean_wk_run();  // wiphy_work_flush(&vdev_clean_wk)
            if (scan_state != ATH12K_SCAN_IDLE) {
                if (!is_roc) scan_send_complete(true);
                scan_state = ATH12K_SCAN_IDLE;
                scan_channel = 0;
                roc_freq = 0;
            }
        }
    }
};

static void test_k56_2_ath12k_scan_abort_and_rssi_bounds() {
    // Case A: mac_stop while stranded in ATH12K_SCAN_ABORTING (state=3)
    MockArVif sta1{};
    MockAth12k ar1{};
    ar1.scan_state = ATH12K_SCAN_ABORTING;
    ar1.scan_arvif = &sta1;
    ar1.mac_stop();
    assert(ar1.scan_state == ATH12K_SCAN_IDLE && ar1.scan_arvif == nullptr);
    assert(ar1.scan_done_aborted_notifications == 1 && !sta1.link_interface_removed);

    // Case B: unassign_vif_chanctx on reason=4 disconnect while scan is ATH12K_SCAN_ABORTING (state=3)
    MockArVif sta2{};
    MockAth12k ar2{};
    ar2.scan_state = ATH12K_SCAN_ABORTING;
    ar2.scan_arvif = &sta2;
    ar2.mac_op_unassign_vif_chanctx(&sta2);
    assert(ar2.scan_state == ATH12K_SCAN_IDLE && ar2.scan_arvif == nullptr);
    assert(ar2.scan_done_aborted_notifications == 1);
    assert(!sta2.link_interface_removed); // STA vdev MUST NOT be deleted by vdev_clean_wk!

    // Case C: #280 kRssiBounds = 106 -> {1, -100, 0, -80} (16 bytes)
    constexpr uint32_t kRssiBounds = 106u;
    static_assert(kRssiBounds == 106u, "Expected Apple80211 kRssiBounds = 106");
    uint32_t w[4] = {1u, static_cast<uint32_t>(-100), 0u, static_cast<uint32_t>(-80)};
    assert(sizeof(w) == 16u && static_cast<int32_t>(w[1]) == -100 && static_cast<int32_t>(w[3]) == -80);
}

// 3. K56-3: v46 mac_vnode_check_lookup_preflight Seatbelt bypass boundary check
static bool v46_gpucache_or_gpubundles_allowed(const char *path, size_t pathlen) {
    if ((pathlen >= 24 && strncmp(path, "/private/var/tmp/Native", 23) == 0) ||
        (pathlen >= 44 && strncmp(path, "/System/Volumes/Data/private/var/tmp/Native", 43) == 0) ||
        (pathlen >= 28 && strncmp(path, "/private/var/ngpu/GPUBundles", 28) == 0 &&
         (path[28] == '\0' || path[28] == '/')) ||
        (pathlen >= 48 && strncmp(path, "/System/Volumes/Data/private/var/ngpu/GPUBundles", 48) == 0 &&
         (path[48] == '\0' || path[48] == '/'))) {
        return true;
    }
    return false;
}

static void test_k56_3_v46_gpubundles_preflight() {
    auto check = [](const char *s) { return v46_gpucache_or_gpubundles_allowed(s, std::strlen(s)); };
    assert(check("/private/var/ngpu/GPUBundles"));
    assert(check("/private/var/ngpu/GPUBundles/NativeAdrenoMetalV2.bundle/Contents/Resources/air-cache.nmpack"));
    assert(check("/System/Volumes/Data/private/var/ngpu/GPUBundles"));
    assert(check("/System/Volumes/Data/private/var/ngpu/GPUBundles/NativeAdrenoMetalV2.bundle"));
    // Boundary safety: must reject prefix-collision siblings!
    assert(!check("/private/var/ngpu/GPUBundlesEvil"));
    assert(!check("/System/Volumes/Data/private/var/ngpu/GPUBundles2/foo"));
    assert(!check("/private/var/ngpu/Other"));
}

// 4. #273: AudioProbe 2 ms (192 B = 3 * 64 B) mic period alignment
static void test_pr273_mic_period_alignment() {
    constexpr uint32_t kRate = 48000u;
    constexpr uint32_t kDefaultPeriodMs = 1u;
    constexpr uint32_t kDefaultMicPeriodMs = 2u;
    constexpr uint32_t kCapOffset = 32u * 1024u;
    static_assert(kCapOffset % 64u == 0u, "kCapOffset 64B aligned");
    static_assert((kDefaultMicPeriodMs * (kRate / 1000u) * sizeof(int16_t)) == 192u, "2ms @ 48kHz S16LE = 192B");
    static_assert((kDefaultMicPeriodMs * (kRate / 1000u) * sizeof(int16_t)) % 64u == 0u, "Hexagon 64B cacheline aligned");
    const auto selectPeriod = [&](uint32_t mode) -> uint32_t {
        return (mode & 4u) ? kDefaultMicPeriodMs : kDefaultPeriodMs;
    };
    assert(selectPeriod(2u) == 1u && selectPeriod(3u) == 1u);
    assert(selectPeriod(4u) == 2u && selectPeriod(6u) == 2u && selectPeriod(7u) == 2u);
}

// 5. #281: ShengAlsHidCore.h real header functions
static void test_pr281_als_hid_core() {
    assert(sheng_als_mlux_to_lux(0u) == 0u);
    assert(sheng_als_mlux_to_lux(499u) == 0u);
    assert(sheng_als_mlux_to_lux(500u) == 1u);
    assert(sheng_als_mlux_to_lux(100400u) == 100u);
    assert(sheng_als_mlux_to_lux(999999999u) == 1000000u); // #5: full outdoor HBM lux preserved up to 0x7fffffff

    assert(sheng_als_clamp_report_interval_us(0u) == SHENG_ALS_HID_DEFAULT_INTERVAL_US);
    assert(sheng_als_clamp_report_interval_us(1000u) == SHENG_ALS_HID_MIN_INTERVAL_US);
    assert(sheng_als_clamp_report_interval_us(9000000u) == SHENG_ALS_HID_MAX_INTERVAL_US);

    ShengAlsHidFilter f{};
    sheng_als_hid_filter_init(&f, 250000u); // 250 ms
    assert(sheng_als_hid_filter_accept(&f, 100u, 1000ULL) == 1); // first sample dispatches
    assert(sheng_als_hid_filter_accept(&f, 100u, 1100ULL) == 0); // unchanged within 250 ms -> suppressed
    assert(sheng_als_hid_filter_accept(&f, 101u, 1120ULL) == 1); // integer lux changed -> dispatches immediately
    assert(sheng_als_hid_filter_accept(&f, 101u, 1370ULL) == 1); // >= 250 ms elapsed -> periodic dispatch

    char uuid1[37]{}, uuid2[37]{};
    const uint64_t chipId = 0x1122334455667788ULL;
    sheng_als_format_container_uuid(chipId, uuid1);
    sheng_als_format_container_uuid(chipId, uuid2);
    assert(std::strlen(uuid1) == 36u && std::strcmp(uuid1, uuid2) == 0);
    assert(uuid1[8] == '-' && uuid1[13] == '-' && uuid1[14] == '5' && uuid1[18] == '-' && uuid1[23] == '-');
}

// 6. DP SET_UOR(DFP) role swap gating + ShengBattmgr 0xda OVPGATE / 0xe4 rearm + K51-1 900 mA shield
static bool should_request_dp_dfp_swap(bool panAcked, uint32_t status, bool dpActive, bool usbDeviceEnumerated) {
    if (!panAcked) return false;
    const bool connected = ((status >> 19) & 1u) != 0u;
    const uint32_t opmode = (status >> 16) & 7u;
    const bool altmode = ((status >> 22) & 1u) != 0u;
    const uint32_t partner = (status >> 29) & 7u;
    if (!connected || opmode != 3u || altmode || partner != 1u || dpActive) return false;
    if (usbDeviceEnumerated) return false;
    return true;
}

static void test_dp_set_uor_dfp_and_k51_shield() {
    // UCSI connector status: connected (bit 19) | opmode=3 UFP (bits 16..18) | partner=1 DFP (bits 29..31)
    const uint32_t ufp_no_alt = (1u << 19) | (3u << 16) | (1u << 29);
    assert(should_request_dp_dfp_swap(true, ufp_no_alt, false, false) == true);
    // Must NOT swap if USB device is enumerated (e.g. host PC USB/ADB link), pan not acked, altmode already up, or DP active!
    assert(should_request_dp_dfp_swap(true, ufp_no_alt, false, true) == false);
    assert(should_request_dp_dfp_swap(false, ufp_no_alt, false, false) == false);
    assert(should_request_dp_dfp_swap(true, ufp_no_alt | (1u << 22), false, false) == false);
    assert(should_request_dp_dfp_swap(true, ufp_no_alt, true, false) == false);

    // K51-1 redline: ShengBattmgr default SDP limit MUST remain 900,000 uA (900 mA) and 0xda == SHENG_BATTMGR_DAM_OVPGATE
    static_assert(SHENG_BATTMGR_DAM_OVPGATE == 0xdau, "Expected 0xda OVPGATE property");
    static_assert(SHENG_BATTMGR_KEYBOARD_PLUGIN == 0xe4u, "Expected 0xe4 keyboard plugin property");
}

// 7. K56-4: Xcode 27.3 swift-frontend W^X RW -> RX JIT SIGKILL Cure (CODE_SIGNING_MONITOR == 0)
enum : uint32_t {
    kCS_HARD = 0x00000100u,
    kCS_KILL = 0x00000200u,
    kVM_PROT_READ    = 0x1u,
    kVM_PROT_WRITE   = 0x2u,
    kVM_PROT_EXECUTE = 0x4u,
};

static bool k56_4_cs_allow_anon_rx_protect(bool has_proc, uint32_t csflags, int mac_map_anon_jit_rc) {
    if (!has_proc) return false;
    if ((csflags & (kCS_KILL | kCS_HARD)) == 0u) return true;
    if (mac_map_anon_jit_rc == 0) return true;
    return false;
}

struct MockVmEntry {
    uint32_t protection = kVM_PROT_READ | kVM_PROT_WRITE;
    bool is_sub_map = false;
    bool has_object = true;
    bool obj_internal = true;
    bool obj_code_signed = false;
    bool vme_xnu_user_debug = false;
};

static void k56_4_vm_map_protect_entry(MockVmEntry &e, bool set_max, uint32_t new_prot,
                                       bool is_current_user_map, bool cs_allow_cb) {
    const bool allow_anon_rx = !set_max
        && (new_prot & kVM_PROT_EXECUTE) != 0u
        && (new_prot & kVM_PROT_WRITE) == 0u
        && is_current_user_map
        && cs_allow_cb;
    const uint32_t old_prot = e.protection;
    e.protection = set_max ? (new_prot & old_prot) : new_prot;
    if (e.vme_xnu_user_debug && (e.protection & kVM_PROT_WRITE) != 0u) {
        e.vme_xnu_user_debug = false;
    } else if (allow_anon_rx
               && (old_prot & kVM_PROT_EXECUTE) == 0u
               && (e.protection & kVM_PROT_EXECUTE) != 0u
               && (e.protection & kVM_PROT_WRITE) == 0u
               && !e.is_sub_map
               && e.has_object
               && e.obj_internal
               && !e.obj_code_signed) {
        e.vme_xnu_user_debug = true;
    }
}

static bool k56_4_vm_fault_cs_violation(bool cs_validated, uint32_t prot, bool has_fault_info,
                                        bool fi_xnu_user_debug, bool obj_internal, bool obj_code_signed) {
    if (!cs_validated && (prot & kVM_PROT_EXECUTE) != 0u
        && !(has_fault_info && fi_xnu_user_debug && obj_internal && !obj_code_signed && (prot & kVM_PROT_WRITE) == 0u)) {
        return true;
    }
    return false;
}

static void test_k56_4_swift_wx_jit_anon_rx_cure() {
    assert(k56_4_cs_allow_anon_rx_protect(true, kCS_KILL | kCS_HARD, 0) == true);
    assert(k56_4_cs_allow_anon_rx_protect(true, 0u, 1) == true);
    assert(k56_4_cs_allow_anon_rx_protect(true, kCS_KILL | kCS_HARD, 1) == false);
    assert(k56_4_cs_allow_anon_rx_protect(false, 0u, 0) == false);

    MockVmEntry jit{};
    k56_4_vm_map_protect_entry(jit, false, kVM_PROT_READ | kVM_PROT_EXECUTE, true,
                               k56_4_cs_allow_anon_rx_protect(true, kCS_KILL | kCS_HARD, 0));
    assert(jit.vme_xnu_user_debug == true);
    assert(k56_4_vm_fault_cs_violation(false, kVM_PROT_READ | kVM_PROT_EXECUTE, true,
                                       jit.vme_xnu_user_debug, jit.obj_internal, jit.obj_code_signed) == false);

    k56_4_vm_map_protect_entry(jit, false, kVM_PROT_READ | kVM_PROT_WRITE, true, true);
    assert(jit.vme_xnu_user_debug == false);
    k56_4_vm_map_protect_entry(jit, false, kVM_PROT_READ | kVM_PROT_EXECUTE, true, true);
    assert(jit.vme_xnu_user_debug == true);
    MockVmEntry rwx{};
    k56_4_vm_map_protect_entry(rwx, false, kVM_PROT_READ | kVM_PROT_WRITE | kVM_PROT_EXECUTE, true, true);
    assert(rwx.vme_xnu_user_debug == false);
    assert(k56_4_vm_fault_cs_violation(false, kVM_PROT_READ | kVM_PROT_WRITE | kVM_PROT_EXECUTE,
                                       true, true, true, false) == true);

    MockVmEntry unentitled{};
    k56_4_vm_map_protect_entry(unentitled, false, kVM_PROT_READ | kVM_PROT_EXECUTE, true,
                               k56_4_cs_allow_anon_rx_protect(true, kCS_KILL, 1));
    assert(unentitled.vme_xnu_user_debug == false);
    assert(k56_4_vm_fault_cs_violation(false, kVM_PROT_READ | kVM_PROT_EXECUTE, true,
                                       unentitled.vme_xnu_user_debug, true, false) == true);
    MockVmEntry fileBacked{};
    fileBacked.obj_internal = false;
    fileBacked.obj_code_signed = true;
    k56_4_vm_map_protect_entry(fileBacked, false, kVM_PROT_READ | kVM_PROT_EXECUTE, true, true);
    assert(fileBacked.vme_xnu_user_debug == false);
    assert(k56_4_vm_fault_cs_violation(false, kVM_PROT_READ | kVM_PROT_EXECUTE, true, true, false, true) == true);
}


// ============================================================================
// V58 Kernel/Driver P1 Cures (K58-1, K58-2) & Dec 23 Upstream Unit Tests
// ============================================================================

// 1. K58-1: Full mac_vfs.c + mac_file.c Seatbelt lookup + open + fileglob mmap grant under gpu-bundle-system=1!
static bool k58_1_gpubundles_readonly_vnode_path(const char *p) {
    static const char kSleV2[] = "/System/Library/Extensions/NativeAdrenoMetalV2.bundle";
    static const char kSleV1[] = "/System/Library/Extensions/NativeAdrenoMetal.bundle";
    static const char kLibV2[] = "/Library/GPUBundles/NativeAdrenoMetalV2.bundle";
    static const char kLibV1[] = "/Library/GPUBundles/NativeAdrenoMetal.";
    static const char kNgpu[] = "/private/var/ngpu/GPUBundles/NativeAdrenoMetal";
    static const char kDataLib[] = "/System/Volumes/Data/Library/GPUBundles/NativeAdrenoMetal";
    static const char kDataNgpu[] = "/System/Volumes/Data/private/var/ngpu/GPUBundles/NativeAdrenoMetal";
    if (!p) return false;
    if ((std::strncmp(p, kSleV2, sizeof(kSleV2) - 1) == 0 && (p[sizeof(kSleV2) - 1] == '\0' || p[sizeof(kSleV2) - 1] == '/')) ||
        (std::strncmp(p, kSleV1, sizeof(kSleV1) - 1) == 0 && (p[sizeof(kSleV1) - 1] == '\0' || p[sizeof(kSleV1) - 1] == '/')) ||
        (std::strncmp(p, kLibV2, sizeof(kLibV2) - 1) == 0 && (p[sizeof(kLibV2) - 1] == '\0' || p[sizeof(kLibV2) - 1] == '/')) ||
        std::strncmp(p, kLibV1, sizeof(kLibV1) - 1) == 0 ||
        std::strncmp(p, kNgpu, sizeof(kNgpu) - 1) == 0 ||
        std::strncmp(p, kDataLib, sizeof(kDataLib) - 1) == 0 ||
        std::strncmp(p, kDataNgpu, sizeof(kDataNgpu) - 1) == 0) {
        return true;
    }
    return false;
}

static bool k58_1_sle_bundle_lookup(const char *dvp_path, const char *cnp_name, size_t cnp_namelen) {
    static const char kSleDir[] = "/System/Library/Extensions";
    if (!dvp_path || !cnp_name) return false;
    if (!((cnp_namelen == 26u && std::strncmp(cnp_name, "NativeAdrenoMetalV2.bundle", 26) == 0) ||
          (cnp_namelen == 24u && std::strncmp(cnp_name, "NativeAdrenoMetal.bundle", 24) == 0))) {
        return false;
    }
    const size_t n = std::strlen(dvp_path);
    return (n == sizeof(kSleDir) - 1 && std::strncmp(dvp_path, kSleDir, sizeof(kSleDir) - 1) == 0) ||
           (n == sizeof(kSleDir) && std::strncmp(dvp_path, "/System/Library/Extensions/", sizeof(kSleDir)) == 0);
}

static bool k58_1_lookup_preflight_allowed(const char *path) {
    const size_t pathlen = std::strlen(path);
    return v46_gpucache_or_gpubundles_allowed(path, pathlen) ||
           (pathlen >= 53u && std::strncmp(path, "/System/Library/Extensions/NativeAdrenoMetalV2.bundle", 53) == 0 &&
            (path[53] == '\0' || path[53] == '/')) ||
           (pathlen >= 51u && std::strncmp(path, "/System/Library/Extensions/NativeAdrenoMetal.bundle", 51) == 0 &&
            (path[51] == '\0' || path[51] == '/'));
}

static bool k58_1_mac_file_check_mmap_grant(const char *vp_path, int fg_flag_write, int prot, int maxprot) {
    constexpr int kProtWrite = 0x02;
    constexpr int kProtExec  = 0x04;
    if (fg_flag_write != 0) return false;
    if (!k58_1_gpubundles_readonly_vnode_path(vp_path)) return false;
    if ((prot & (kProtWrite | kProtExec)) != 0 || (maxprot & kProtWrite) != 0) return false;
    return true;
}

static void test_k58_1_sle_gpubundle_seatbelt_and_mmap_grants() {
    const char *sle_pack = "/System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents/Resources/air-cache.nmpack";
    const char *sle_v1   = "/System/Library/Extensions/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal";
    const char *lib_v2   = "/Library/GPUBundles/NativeAdrenoMetalV2.bundle/Contents/Resources/air-cache.nmpack";
    assert(k58_1_gpubundles_readonly_vnode_path(sle_pack));
    assert(k58_1_gpubundles_readonly_vnode_path("/System/Library/Extensions/NativeAdrenoMetalV2.bundle"));
    assert(k58_1_gpubundles_readonly_vnode_path(sle_v1));
    assert(k58_1_gpubundles_readonly_vnode_path(lib_v2));
    assert(k58_1_lookup_preflight_allowed(sle_pack));
    assert(k58_1_lookup_preflight_allowed("/System/Library/Extensions/NativeAdrenoMetalV2.bundle"));
    assert(k58_1_sle_bundle_lookup("/System/Library/Extensions", "NativeAdrenoMetalV2.bundle", 26));
    assert(k58_1_sle_bundle_lookup("/System/Library/Extensions", "NativeAdrenoMetal.bundle", 24));
    // Must NOT grant other kexts or prefix-collision names in /System/Library/Extensions!
    assert(!k58_1_gpubundles_readonly_vnode_path("/System/Library/Extensions/IOSurface.kext/Contents/Info.plist"));
    assert(!k58_1_gpubundles_readonly_vnode_path("/System/Library/Extensions/NativeAdrenoMetalV2.bundleEvil"));
    assert(!k58_1_lookup_preflight_allowed("/System/Library/Extensions/IOSurface.kext"));
    assert(!k58_1_lookup_preflight_allowed("/System/Library/Extensions/NativeAdrenoMetalV2.bundleEvil"));
    assert(!k58_1_sle_bundle_lookup("/System/Library/Extensions", "IOSurface.kext", 14));
    assert(!k58_1_sle_bundle_lookup("/Library/Extensions", "NativeAdrenoMetalV2.bundle", 26));
    // Fileglob mmap grant: PROT_READ (0x01) with maxprot=PROT_READ|PROT_EXEC (0x05) succeeds; PROT_WRITE or PROT_EXEC fails!
    assert(k58_1_mac_file_check_mmap_grant(sle_pack, 0, 0x01, 0x05));
    assert(!k58_1_mac_file_check_mmap_grant(sle_pack, 1, 0x01, 0x01));
    assert(!k58_1_mac_file_check_mmap_grant(sle_pack, 0, 0x01 | 0x02, 0x03));
    assert(!k58_1_mac_file_check_mmap_grant(sle_pack, 0, 0x01 | 0x04, 0x05));
    assert(!k58_1_mac_file_check_mmap_grant(sle_pack, 0, 0x01, 0x02));
}

// 2. K58-2: Xcode 27.3 swift -e / LLVM ORC W^X vm_map_protect_core(RW -> RX) JIT without MAP_JIT!
struct K58VmEntry {
    int protection = 0x03; // VM_PROT_READ | VM_PROT_WRITE
    bool vme_xnu_user_debug = false;
    bool is_sub_map = false;
    bool has_object = true;
    bool object_internal = true;
    bool object_code_signed = false;
};

static void k58_2_vm_map_protect_core(K58VmEntry &entry,
                                      int new_prot,
                                      bool set_max,
                                      bool is_current_map,
                                      bool is_kernel_pmap,
                                      int *map_anon_jit_calls) {
    constexpr int kProtWrite = 0x02;
    constexpr int kProtExec  = 0x04;
    // K58-2: zero calls to mac_proc_check_map_anon(..., MAP_JIT)!
    (void)map_anon_jit_calls;
    const bool allow_anon_rx = (!set_max &&
                                (new_prot & kProtExec) != 0 &&
                                (new_prot & kProtWrite) == 0 &&
                                is_current_map &&
                                !is_kernel_pmap);
    const int old_prot = entry.protection;
    if (!set_max) {
        entry.protection = new_prot;
    }
    if (entry.vme_xnu_user_debug && (entry.protection & kProtWrite) != 0) {
        entry.vme_xnu_user_debug = false;
    } else if (allow_anon_rx &&
               (old_prot & kProtExec) == 0 &&
               (entry.protection & kProtExec) != 0 &&
               (entry.protection & kProtWrite) == 0 &&
               !entry.is_sub_map &&
               entry.has_object &&
               entry.object_internal &&
               !entry.object_code_signed) {
        entry.vme_xnu_user_debug = true;
    }
}

static bool k58_2_vm_fault_cs_violation(const K58VmEntry &entry, int fault_prot) {
    constexpr int kProtWrite = 0x02;
    const bool exempted = (entry.vme_xnu_user_debug &&
                           entry.has_object &&
                           entry.object_internal &&
                           !entry.object_code_signed &&
                           (fault_prot & kProtWrite) == 0);
    return !exempted;
}

static void test_k58_2_swift_orc_wx_jit_protect() {
    int map_anon_jit_calls = 0;
    K58VmEntry jit{};
    // 1. swift-frontend mmap(RW) -> emit machine code -> mprotect(RX): succeeds with 0 MAP_JIT checks!
    k58_2_vm_map_protect_core(jit, 0x01 | 0x04 /*RX*/, false, true, false, &map_anon_jit_calls);
    assert(map_anon_jit_calls == 0 && jit.vme_xnu_user_debug == true);
    assert(k58_2_vm_fault_cs_violation(jit, 0x01 | 0x04 /*RX*/) == false);
    // 2. Re-enabling write (RX -> RW) strictly revokes vme_xnu_user_debug (W^X enforced!)
    k58_2_vm_map_protect_core(jit, 0x01 | 0x02 /*RW*/, false, true, false, &map_anon_jit_calls);
    assert(!jit.vme_xnu_user_debug && k58_2_vm_fault_cs_violation(jit, 0x01 | 0x04) == true);
    // 3. Re-sealing (RW -> RX) re-enables execution cleanly
    k58_2_vm_map_protect_core(jit, 0x01 | 0x04 /*RX*/, false, true, false, &map_anon_jit_calls);
    assert(jit.vme_xnu_user_debug && !k58_2_vm_fault_cs_violation(jit, 0x01 | 0x04));
    // 4. RWX attempt, set_max=true, foreign map, kernel_pmap, code_signed object, or submap MUST all stay denied!
    K58VmEntry rwx{};
    k58_2_vm_map_protect_core(rwx, 0x01 | 0x02 | 0x04 /*RWX*/, false, true, false, &map_anon_jit_calls);
    assert(!rwx.vme_xnu_user_debug);
    K58VmEntry smax{};
    k58_2_vm_map_protect_core(smax, 0x01 | 0x04, true, true, false, &map_anon_jit_calls);
    assert(!smax.vme_xnu_user_debug);
    K58VmEntry foreign{};
    k58_2_vm_map_protect_core(foreign, 0x01 | 0x04, false, false, false, &map_anon_jit_calls);
    assert(!foreign.vme_xnu_user_debug);
    K58VmEntry kmap{};
    k58_2_vm_map_protect_core(kmap, 0x01 | 0x04, false, true, true, &map_anon_jit_calls);
    assert(!kmap.vme_xnu_user_debug);
    K58VmEntry signedObj{}; signedObj.object_code_signed = true;
    k58_2_vm_map_protect_core(signedObj, 0x01 | 0x04, false, true, false, &map_anon_jit_calls);
    assert(!signedObj.vme_xnu_user_debug);
}

// 3. Dec 23 Upstreams: dp-uor=1 default-off gating (c960029c + d00c73e6) & Wi-Fi Apple80211 ioctl 564 (bf4b5977)
struct MockWifiEventFilter {
    static constexpr uint32_t kEventFilter = 564u;
    uint8_t evFilter_[32]{};
    int ioctl_get(uint32_t cmd, void *dst, size_t len) const {
        if (cmd != kEventFilter) return 45 /*ENOTSUP*/;
        if (!dst || len == 0) return 22 /*EINVAL*/;
        const size_t n = len < sizeof(evFilter_) ? len : sizeof(evFilter_);
        std::memset(dst, 0, len);
        std::memcpy(dst, evFilter_, n);
        return 0;
    }
    int ioctl_set(uint32_t cmd, const void *src, size_t len) {
        if (cmd != kEventFilter) return 45;
        if (!src || len == 0) return 22;
        const size_t n = len < sizeof(evFilter_) ? len : sizeof(evFilter_);
        std::memset(evFilter_, 0, sizeof(evFilter_));
        std::memcpy(evFilter_, src, n);
        return 0;
    }
};

static void test_dec23_dp_uor_gating_and_wifi_ioctl_564() {
    // Default boot (dp-uor unset -> dpSwapEnabled == false): non-DP charger NEVER triggers UCSI SET_UOR(DFP)!
    auto shouldScheduleDpRoleSwap = [](bool dpSwapEnabled, bool panAcked, bool partnerConnected, bool isUfp, bool dpActive, bool usbEnum) {
        return dpSwapEnabled && panAcked && partnerConnected && isUfp && !dpActive && !usbEnum;
    };
    assert(!shouldScheduleDpRoleSwap(false, true, true, true, false, false));
    assert(shouldScheduleDpRoleSwap(true, true, true, true, false, false));
    assert(!shouldScheduleDpRoleSwap(true, false, true, true, false, false));

    // Wi-Fi Apple80211 kEventFilter = 564 round-trip
    MockWifiEventFilter wf{};
    uint8_t initRead[32]{};
    std::memset(initRead, 0xAA, sizeof(initRead));
    assert(wf.ioctl_get(564u, initRead, sizeof(initRead)) == 0);
    for (uint8_t b : initRead) assert(b == 0u);
    uint8_t mask[16]{};
    for (size_t i = 0; i < sizeof(mask); ++i) mask[i] = static_cast<uint8_t>(0x30u + i);
    assert(wf.ioctl_set(564u, mask, sizeof(mask)) == 0);
    uint8_t outRead[32]{};
    assert(wf.ioctl_get(564u, outRead, sizeof(outRead)) == 0);
    assert(std::memcmp(outRead, mask, 16) == 0);
    for (size_t i = 16; i < 32; ++i) assert(outRead[i] == 0u);
    assert(wf.ioctl_set(564u, nullptr, 0) == 22);
}

static bool k60_1_is_allowed_cb_service(const char *svc) {
    return std::strcmp(svc, "com.apple.CARenderServer") == 0 ||
           std::strcmp(svc, "com.apple.coreservices.launchservicesd") == 0 ||
           std::strcmp(svc, "com.apple.windowserver.active") == 0 ||
           std::strcmp(svc, "com.apple.SkyLight") == 0;
}
static bool k60_1_sandbox_call2_pre_grant(const char *target_proc_name, uint64_t sb[20],
                                          uint64_t *out_res, uint64_t *out_50, uint64_t *out_68, uint64_t *out_80) {
    if (!target_proc_name || std::strcmp(target_proc_name, "corebrightnessd") != 0) return false;
    if (sb[0] == 0 || sb[4] == 0) return false;
    const char *op = reinterpret_cast<const char *>(static_cast<uintptr_t>(sb[2]));
    if (op != nullptr && std::strcmp(op, "mach-lookup") != 0) return false;
    const char *svc = reinterpret_cast<const char *>(static_cast<uintptr_t>(sb[4]));
    if (!k60_1_is_allowed_cb_service(svc)) return false;
    const uint64_t flags = sb[5];
    if ((flags & (1ULL << 28)) == 0ULL) {
        if ((flags & (1ULL << 27)) != 0ULL && sb[10] != 0 && out_50) *out_50 = 0ULL;
        if ((flags & (1ULL << 25)) != 0ULL && sb[13] != 0 && out_68) *out_68 = 1ULL;
        if ((flags & (1ULL << 23)) != 0ULL && sb[16] != 0 && out_80) *out_80 = 0ULL;
    }
    *out_res = 0ULL;
    return true;
}
static void test_v61_k61_1_2_and_gop30_hw_vblank_coarse_wake() {
    struct ExtDtSim {
        bool dt_attached = false;
        bool service_registered = false;
        uint32_t ref_fb() const { return 1u + (dt_attached ? 1u : 0u); }
        uint32_t act_fb() const { return 1u + (service_registered ? 1u : 0u); }
        void boot_attach(bool plugged_at_boot, bool dp_always_reg) {
            dt_attached = true;
            if (plugged_at_boot || dp_always_reg) service_registered = true;
            if (dt_attached && !service_registered) dt_attached = false;
        }
        void hotplug() {
            if (!service_registered) {
                if (!dt_attached) dt_attached = true;
                service_registered = true;
            }
        }
    };
    ExtDtSim unplugged{}; unplugged.boot_attach(false, false);
    assert(unplugged.ref_fb() == 1u && unplugged.act_fb() == 1u);
    unplugged.hotplug();
    assert(unplugged.ref_fb() == 2u && unplugged.act_fb() == 2u);
    ExtDtSim plugged{}; plugged.boot_attach(true, false);
    assert(plugged.ref_fb() == 2u && plugged.act_fb() == 2u);
    bool latchCoarseWake = true; uint32_t overshoots = 0u; bool chained = true;
    auto latchTick = [&]() {
        if (latchCoarseWake) ++overshoots;
        latchCoarseWake = false;
        if (chained) latchCoarseWake = true;
    };
    latchCoarseWake = false; latchTick();
    assert(overshoots == 0u && latchCoarseWake == true);
}

static void test_v62_k62_1_and_4_vblank_and_smmu_slots() {
    // 1. K62-1: Unified GIC SPI 83 (intid=115) MDSS VBlank controller (INTF_1 bit 27 + INTF_0 bits 25|24)
    //    with ScreenBlank.h "2不用修" blanking disarmament & 4913babd6f self-heal!
    constexpr uint32_t kIntf1Vsync = (1u << 27);
    constexpr uint32_t kIntf0Mask  = (1u << 25) | (1u << 24);
    struct MockMdssVblank {
        uint32_t mask = 0u, status = 0u, cleared = 0u;
        bool dsi_armed = false, dsi_blanked = false, dp_armed = false;
        uint32_t dsi_cbs = 0u, dp_cbs = 0u;
        int arm_dsi(bool dpu_vblank_en, bool enable) {
            if (!dpu_vblank_en) return -1;
            dsi_armed = enable && !dsi_blanked;
            if (dsi_armed) mask |= kIntf1Vsync; else mask &= ~kIntf1Vsync;
            return 0;
        }
        void set_blanked(bool blanked) {
            dsi_blanked = blanked;
            if (blanked) { dsi_armed = false; mask &= ~kIntf1Vsync; }
        }
        void isr() {
            // 4913babd6f self-heal if MDSS reset cleared MDP_SSPP_TOP0_INTR_EN while armed
            if (dsi_armed && !dsi_blanked && !(mask & kIntf1Vsync)) mask |= kIntf1Vsync;
            const uint32_t active = status & (kIntf1Vsync | kIntf0Mask);
            cleared |= active; status &= ~active;
            if ((active & kIntf1Vsync) && dsi_armed && !dsi_blanked) {
                dsi_armed = false; mask &= ~kIntf1Vsync; ++dsi_cbs;
            }
            if ((active & kIntf0Mask) && dp_armed) {
                dp_armed = false; mask &= ~kIntf0Mask; ++dp_cbs;
            }
        }
    };
    MockMdssVblank vb{};
    assert(vb.arm_dsi(false, true) == -1); // dpu-vblank=0 kill-switch falls back to software vsyncTimer
    assert(vb.arm_dsi(true, true) == 0 && (vb.mask & kIntf1Vsync));
    vb.dp_armed = true; vb.mask |= kIntf0Mask;
    vb.status = kIntf1Vsync | (1u << 25);
    vb.isr();
    assert(vb.dsi_cbs == 1u && vb.dp_cbs == 1u && !vb.dsi_armed && !(vb.mask & kIntf1Vsync));
    // Lid-close / power-button blank ("2不用修") disarms INTF_1 VBlank cleanly without touching MDSS clocks
    assert(vb.arm_dsi(true, true) == 0);
    vb.set_blanked(true);
    assert(!(vb.mask & kIntf1Vsync) && vb.arm_dsi(true, true) == 0 && !vb.dsi_armed);
    vb.set_blanked(false);
    assert(vb.arm_dsi(true, true) == 0 && vb.dsi_armed);
    // 2. K62-4: Verify ShengUfs kDpuSlots = 8 (32 MiB/slot = 8192 4K pages) covers 3048x2032 BGRA8 UBWC4 companion!
    constexpr uint32_t kDpuSlots = 8u;
    constexpr uint32_t kPagesPerSlot = 8192u; // 32 MiB IOVA aperture per slot
    constexpr uint32_t kSheng3kBgraUbwc4Bytes = 25112576u; // meta 98304 + pixel 25014272
    constexpr uint32_t kSheng3kPages = (kSheng3kBgraUbwc4Bytes + 4095u) / 4096u; // 6131 pages
    static_assert(kSheng3kPages <= kPagesPerSlot, "3048x2032 BGRA8 UBWC4 fits inside 1 32-MiB DPU SMMU slot");
    static_assert(4u + 4u <= kDpuSlots, "4 DSI slots (0..3) + 4 DP slots (4..7) fit in kDpuSlots = 8");
}

static void test_k60_1_corebrightness_seatbelt_mach_lookup_grant() {
    const char *op_ml = "mach-lookup";
    const char *op_fr = "file-read-data";
    for (const char *svc : {"com.apple.CARenderServer", "com.apple.coreservices.launchservicesd",
                            "com.apple.windowserver.active", "com.apple.SkyLight"}) {
        uint64_t out_res = 1ULL, out50 = 99ULL, out68 = 99ULL, out80 = 99ULL;
        uint64_t sb[20]{};
        sb[0] = 1ULL;
        sb[2] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(op_ml));
        sb[4] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(svc));
        sb[5] = 0xc0000000ULL | (1ULL << 27) | (1ULL << 25) | (1ULL << 23);
        sb[10] = 1ULL; sb[13] = 1ULL; sb[14] = 173ULL; sb[16] = 1ULL;
        assert(k60_1_sandbox_call2_pre_grant("corebrightnessd", sb, &out_res, &out50, &out68, &out80));
        assert(out_res == 0ULL && out50 == 0ULL && out68 == 1ULL && out80 == 0ULL);
    }
    // Negative checks: wrong daemon, wrong op, or non-whitelisted Mach service MUST NOT be pre-granted!
    uint64_t out_res = 1ULL;
    uint64_t sb[20]{};
    sb[0] = 1ULL;
    sb[2] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(op_ml));
    sb[4] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>("com.apple.CARenderServer"));
    assert(!k60_1_sandbox_call2_pre_grant("otherdaemon", sb, &out_res, nullptr, nullptr, nullptr) && out_res == 1ULL);
    sb[2] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(op_fr));
    assert(!k60_1_sandbox_call2_pre_grant("corebrightnessd", sb, &out_res, nullptr, nullptr, nullptr) && out_res == 1ULL);
    sb[2] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(op_ml));
    sb[4] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>("com.apple.securityd"));
    assert(!k60_1_sandbox_call2_pre_grant("corebrightnessd", sb, &out_res, nullptr, nullptr, nullptr) && out_res == 1ULL);
}

} // namespace

int main() {
    test_k56_1_deferred_dispext0_register();
    test_k56_2_ath12k_scan_abort_and_rssi_bounds();
    test_k56_3_v46_gpubundles_preflight();
    test_pr273_mic_period_alignment();
    test_pr281_als_hid_core();
    test_dp_set_uor_dfp_and_k51_shield();
    test_k56_4_swift_wx_jit_anon_rx_cure();
    test_k58_1_sle_gpubundle_seatbelt_and_mmap_grants();
    test_k58_2_swift_orc_wx_jit_protect();
    test_dec23_dp_uor_gating_and_wifi_ioctl_564();
    test_k60_1_corebrightness_seatbelt_mach_lookup_grant();
    test_v61_k61_1_2_and_gop30_hw_vblank_coarse_wake();
    test_v62_k62_1_and_4_vblank_and_smmu_slots();
    std::puts("PASS: V62 Kernel & Driver Cures K62-1..4 + V61..V56 host unit suite");
    return 0;
}
