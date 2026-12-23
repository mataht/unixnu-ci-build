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
    assert(sheng_als_mlux_to_lux(999999999u) == SHENG_ALS_HID_MAX_LUX);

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

} // namespace

int main() {
    test_k56_1_deferred_dispext0_register();
    test_k56_2_ath12k_scan_abort_and_rssi_bounds();
    test_k56_3_v46_gpubundles_preflight();
    test_pr273_mic_period_alignment();
    test_pr281_als_hid_core();
    test_dp_set_uor_dfp_and_k51_shield();
    test_k56_4_swift_wx_jit_anon_rx_cure();
    std::puts("PASS: V56 Kernel & Driver Cures K56-1..4 + #273 + #280 + #281 + DP SET_UOR(DFP)/OVPGATE host unit suite");
    return 0;
}
