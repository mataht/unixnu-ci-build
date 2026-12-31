// SPDX-License-Identifier: BSD-2-Clause-Patent
// Cure NM66-3 Host Verification Suite (Clang++ -std=c++20 -Wall -Wextra -Werror & GCC ASan/UBSan):
//   - Suite 1 (Direct-C++ 120 Hz White-Point Ramp):
//       * 500 consecutive 120 Hz direct-C++ white-point commits (bypassing ObjC commitBrightness*,
//         consuming staged -> committed, resetting staged = NaN, checking !isnan(staged) AND
//         (float)staged != (float)committed across all 8 logged swap fields) with 1, 2 (beginExternalUpdate:
//         + 2ms-throttled NMV2CommandBuffer commit), and 3 pre-swap clamps per frame -> 0 NaNs!
//       * Verifies 2 ms (0.002 s) gNmV2WsNextCmdBufHealTick throttle (< quarter-frame @ 120 Hz).
//       * Verifies readable-getter display across 500 consecutive direct-C++ white-point commits -> 0 NaNs,
//         0 spurious self-heal ObjC commits, and 0 cumulative ULP drift!
//   - Suite 2 (ObjC commitBrightness* & Interleaved C++/ObjC):
//       * 500 consecutive ObjC commitBrightness* commits + 500 interleaved direct-C++ white-point & ObjC
//         commits across ALS (100 -> 169 -> 14 -> 320 lux) & slider (138.015 -> 57.84 -> 3.196 -> 0.0) -> 0 NaNs!
//   - Suite 3 (Direct-C++ Partial Wipe Self-Healing):
//       * Direct-C++ partial wipe setting limit=414.828 / ambient=37 while wiping 7 fields to NaN -> 0 NaNs!
//   - Suite 4 (ci_build_v65.py run_ws_display_brightness_host_test Compatibility):
//       * d1->_amb = 0.0 -> _ambSetterCalls == 0 at init & initial latch, 10-frame beginExternalUpdate:
//         0 duplicate commits, setAmbient:NAN -> 100.0, 57.84 -> 3.196 -> 0.0 dim-to-zero.
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

enum : uint32_t {
    kNmV2BrtBitSdr          = 1u << 0,
    kNmV2BrtBitBrt          = 1u << 1,
    kNmV2BrtBitFiltBrt      = 1u << 2,
    kNmV2BrtBitDigBrt       = 1u << 3,
    kNmV2BrtBitMaxBrt       = 1u << 4,
    kNmV2BrtBitBrtLim       = 1u << 5,
    kNmV2BrtBitIndBrt       = 1u << 6,
    kNmV2BrtBitIndBrtLim    = 1u << 7,
    kNmV2BrtBitAmb          = 1u << 8,
    kNmV2BrtBitFiltAmb      = 1u << 9,
    kNmV2BrtBitLowAmbStr    = 1u << 10,
    kNmV2BrtBitHighAmbStr   = 1u << 11,
    kNmV2BrtBitContrastPres = 1u << 12,
    kNmV2BrtBitContrastEnh  = 1u << 13,
};

static constexpr uint32_t kNmV2PrestageUlpCycle = 11u;
static constexpr float kNmV2MinPosNormalFloat = 1.17549435e-38f;

struct NmV2CommittedBrightnessState {
    bool committed = false;
    bool hasSdr = false, hasBrt = false, hasFilt = false, hasDig = false, hasLim = false, hasAmb = false, hasCe = false;
    double sdr = 0.0, brt = 0.0, filt = 0.0, dig = 0.0, lim = 0.0, amb = 0.0, ce = 0.0;
    uint32_t stagedMask = 0u;
    uint32_t everSetMask = 0u;
    uint32_t prestageParity = 0u;
    double lastSdr = 180.0;
    double lastBrt = 180.0;
    double lastFilt = 180.0;
    double lastDig = 180.0;
    double lastMax = 500.0;
    double lastLim = 500.0;
    double lastInd = 0.0;
    double lastIndLim = 500.0;
    double lastAmb = 100.0;
    double lastFiltAmb = 100.0;
    double lastLowAmbStr = 0.0;
    double lastHighAmbStr = 0.0;
    double lastContrastPres = 0.0;
    double lastContrastEnh = 0.0;
    bool hasPrevCommitFloats = false;
    float prevSdrF = -1.0f;
    float prevMaxF = -1.0f;
    float prevLimF = -1.0f;
    float prevIndF = -1.0f;
    float prevIndLimF = -1.0f;
    float prevAmbF = -1.0f;
    float prevFiltAmbF = -1.0f;
    float prevLowAmbF = -1.0f;
    float prevHighAmbF = -1.0f;
    float prevContrastPresF = -1.0f;
    float prevContrastEnhF = -1.0f;
    uint64_t firstSeenTick = 0ULL;
    uint64_t lastCommitTick = 0ULL;
};

static std::atomic<double> gNmV2WsLastGoodNits{0.0};
static std::atomic<int64_t> gMockIoregMilliNits{138015};
static std::atomic<bool> gNmV2WsEdrLockActive{true};
static std::atomic<bool> gNmV2WsAnyDisplayLatched{false};
static std::atomic<uint64_t> gNmV2WsNextCmdBufHealTick{0};
static std::atomic<uint64_t> gFakeClockUs{1000000ULL};

static thread_local uint32_t sNmV2InInternalRestage = 0u;
struct NmV2ScopedInternalRestage {
    NmV2ScopedInternalRestage() noexcept { ++sNmV2InInternalRestage; }
    ~NmV2ScopedInternalRestage() noexcept { if (sNmV2InInternalRestage > 0u) --sNmV2InInternalRestage; }
};
static thread_local uint32_t sNmV2InSwizzledCommit = 0u;
struct NmV2ScopedSwizzledCommitDepth {
    NmV2ScopedSwizzledCommitDepth() noexcept { ++sNmV2InSwizzledCommit; }
    ~NmV2ScopedSwizzledCommitDepth() noexcept { if (sNmV2InSwizzledCommit > 0u) --sNmV2InSwizzledCommit; }
};
static thread_local uint32_t sNmV2InDisplayUpdateHook = 0u;
struct NmV2ScopedDisplayUpdateDepth {
    NmV2ScopedDisplayUpdateDepth() noexcept { ++sNmV2InDisplayUpdateHook; }
    ~NmV2ScopedDisplayUpdateDepth() noexcept { if (sNmV2InDisplayUpdateHook > 0u) --sNmV2InDisplayUpdateHook; }
};
static thread_local uint32_t sNmV2InSelfHealCommit = 0u;
struct NmV2ScopedSelfHealCommit {
    NmV2ScopedSelfHealCommit() noexcept { ++sNmV2InSelfHealCommit; }
    ~NmV2ScopedSelfHealCommit() noexcept { if (sNmV2InSelfHealCommit > 0u) --sNmV2InSelfHealCommit; }
};
static thread_local uint32_t sNmV2InBeginExternalUpdate = 0u;
struct NmV2ScopedExternalUpdateDepth {
    NmV2ScopedExternalUpdateDepth() noexcept { ++sNmV2InBeginExternalUpdate; }
    ~NmV2ScopedExternalUpdateDepth() noexcept { if (sNmV2InBeginExternalUpdate > 0u) --sNmV2InBeginExternalUpdate; }
};

static std::mutex &nm_v2_latched_displays_mu() {
    static std::mutex &mu = *new std::mutex();
    return mu;
}
static std::unordered_set<uintptr_t> &nm_v2_latched_displays() {
    static std::unordered_set<uintptr_t> &s = *new std::unordered_set<uintptr_t>();
    return s;
}
static std::unordered_map<uintptr_t, NmV2CommittedBrightnessState> &nm_v2_committed_brt() {
    static std::unordered_map<uintptr_t, NmV2CommittedBrightnessState> &m =
        *new std::unordered_map<uintptr_t, NmV2CommittedBrightnessState>();
    return m;
}

static void advance_us(uint64_t dtUs) {
    gFakeClockUs.fetch_add(dtUs, std::memory_order_relaxed);
}

static double nm_v2_resolve_fallback_nits() {
    const double fb = gNmV2WsLastGoodNits.load(std::memory_order_relaxed);
    if (std::isfinite(fb) && fb > 0.0) return fb;
    const int64_t milli = gMockIoregMilliNits.load(std::memory_order_relaxed);
    if (milli > 0) {
        const double seeded = static_cast<double>(milli) / 1000.0;
        gNmV2WsLastGoodNits.store(seeded, std::memory_order_relaxed);
        return seeded;
    }
    return 180.0;
}

static inline float nm_v2_ensure_distinct_commit_float(double val,
                                                       double minAllowed,
                                                       bool hasPrev,
                                                       float prevFloat,
                                                       bool avoidRawCur = false,
                                                       double rawCurVal = NAN) noexcept {
    const float minF = static_cast<float>(minAllowed);
    float f = static_cast<float>(val);
    if (!std::isfinite(f) || f < minF) f = minF;
    const float rawF = static_cast<float>(rawCurVal);
    const bool checkRaw = avoidRawCur && std::isfinite(rawF);
    auto collides = [&](float cand) noexcept -> bool {
        if (hasPrev && cand == prevFloat) return true;
        if (checkRaw && cand == rawF) return true;
        return false;
    };
    if (collides(f)) {
        if (f <= 0.0f && minF <= 0.0f) {
            float c1 = kNmV2MinPosNormalFloat;
            if (!collides(c1)) return c1;
            float c2 = 0.0f;
            if (!collides(c2)) return c2;
            return std::nextafterf(kNmV2MinPosNormalFloat, INFINITY);
        }
        const float dn = (f > minF) ? std::nextafterf(f, -INFINITY) : std::nextafterf(f, INFINITY);
        if (dn >= minF && !collides(dn)) return dn;
        const float up = std::nextafterf(f, INFINITY);
        if (!collides(up)) return up;
        return std::nextafterf(up, INFINITY);
    }
    return f;
}

static inline float nm_v2_step_distinct_ulp_float(double val,
                                                  double minAllowed,
                                                  uint32_t ulpSlot,
                                                  bool hasPrev = false,
                                                  float prevFloat = -1.0f,
                                                  bool avoidRawCur = false,
                                                  double rawCurVal = NAN) noexcept {
    const float minF = static_cast<float>(minAllowed);
    float baseF = static_cast<float>(val);
    if (!std::isfinite(baseF) || baseF < minF) baseF = minF;
    const float rawF = static_cast<float>(rawCurVal);
    const bool checkRaw = avoidRawCur && std::isfinite(rawF);
    auto makeSlot = [&](uint32_t slotIdx) noexcept -> float {
        const uint32_t s = slotIdx % kNmV2PrestageUlpCycle;
        if (s == 0u) return baseF;
        if (baseF <= 0.0f && minF <= 0.0f) {
            float cur = kNmV2MinPosNormalFloat;
            for (uint32_t i = 1u; i < s; ++i) cur = std::nextafterf(cur, INFINITY);
            return cur;
        }
        float cur = baseF;
        for (uint32_t i = 0u; i < s; ++i) {
            const float up = std::nextafterf(cur, INFINITY);
            if (!std::isfinite(up)) break;
            cur = up;
        }
        return cur;
    };
    auto collides = [&](float cand) noexcept -> bool {
        if (hasPrev && cand == prevFloat) return true;
        if (checkRaw && cand == rawF) return true;
        return false;
    };
    for (uint32_t probe = 0u; probe < kNmV2PrestageUlpCycle; ++probe) {
        const float cand = makeSlot(ulpSlot + probe);
        if (!collides(cand)) return cand;
    }
    return nm_v2_ensure_distinct_commit_float(val, minAllowed, hasPrev, prevFloat, avoidRawCur, rawCurVal);
}

static uint32_t nm_v2_ca_brt_field_bit(const char *selName) noexcept {
    if (!selName) return 0u;
    if (std::strcmp(selName, "setSDRBrightness:") == 0) return kNmV2BrtBitSdr;
    if (std::strcmp(selName, "setBrightness:") == 0) return kNmV2BrtBitBrt;
    if (std::strcmp(selName, "setFilteredBrightness:") == 0) return kNmV2BrtBitFiltBrt;
    if (std::strcmp(selName, "setDigitalBrightness:") == 0) return kNmV2BrtBitDigBrt;
    if (std::strcmp(selName, "setMaximumBrightness:") == 0) return kNmV2BrtBitMaxBrt;
    if (std::strcmp(selName, "setBrightnessLimit:") == 0) return kNmV2BrtBitBrtLim;
    if (std::strcmp(selName, "setIndicatorBrightness:") == 0) return kNmV2BrtBitIndBrt;
    if (std::strcmp(selName, "setIndicatorBrightnessLimit:") == 0) return kNmV2BrtBitIndBrtLim;
    if (std::strcmp(selName, "setAmbient:") == 0 ||
        std::strcmp(selName, "setAmbientLux:") == 0 ||
        std::strcmp(selName, "setAmbientBrightness:") == 0) {
        return kNmV2BrtBitAmb;
    }
    if (std::strcmp(selName, "setFilteredAmbient:") == 0) return kNmV2BrtBitFiltAmb;
    if (std::strcmp(selName, "setLowAmbientStrength:") == 0) return kNmV2BrtBitLowAmbStr;
    if (std::strcmp(selName, "setHighAmbientStrength:") == 0) return kNmV2BrtBitHighAmbStr;
    if (std::strcmp(selName, "setContrastPreservation:") == 0) return kNmV2BrtBitContrastPres;
    if (std::strcmp(selName, "setContrastEnhancer:") == 0) return kNmV2BrtBitContrastEnh;
    return 0u;
}

struct SimDisplayInstance;
using CompletionBlock = std::function<void()>;

struct SimObjcClass {
    const char *name = "";
    SimObjcClass *superCls = nullptr;
    std::unordered_map<std::string, std::function<float(const SimDisplayInstance *)>> ownGetters;
    std::unordered_map<std::string, std::function<void(SimDisplayInstance *, float)>> ownSetters;
    std::function<bool(SimDisplayInstance *, int *, CompletionBlock)> ownCommitWithBlock;
    std::function<bool(SimDisplayInstance *, int *, CompletionBlock)> ownForceCommitWithBlock;
    std::function<bool(SimDisplayInstance *, int *)> ownCommit1;
    std::function<void(SimDisplayInstance *)> ownUpdate;
};

struct CaBrightnessPacket {
    float sdr = NAN;
    float swapBrt = NAN;
    float filtBrt = NAN;
    float digBrt = NAN;
    float maxBrt = NAN;
    float limit = NAN;
    float indBrt = NAN;
    float indLim = NAN;
    float ambLux = NAN;
    float filtAmb = NAN;
    float potHeadroom = NAN;
    float headroom = NAN;
    float lowAmbStr = NAN;
    float highAmbStr = NAN;
    float contrastPres = NAN;
    float contrastEnh = NAN;
    float whitePoint0 = 0.3127f;
};

struct SimDisplayInstance {
    SimObjcClass *isa = nullptr;
    CaBrightnessPacket staged{};
    CaBrightnessPacket committed{};
    CaBrightnessPacket pendingSwapDelta{};
    bool hasPendingSwapPacket = false;
    uint32_t baseCommitCalls = 0u;
    uint32_t subCommitCalls = 0u;
    uint32_t directCppWhitePointCommits = 0u;
    uint32_t ambSetterCalls = 0u;
    uint32_t swapCount = 0u;
    uint32_t swapBrightnessNanLines = 0u;
    uint32_t swapAny8FieldNanLines = 0u;

    // Exact QuartzCore CA::WindowServer::IOMFBDisplay delta-swap commit:
    // Any scalar field where staged is NaN OR (float)staged == (float)committed is delta-encoded as NaN!
    void applyDeltaCommitToSwapPacket(uint32_t *counter, CompletionBlock blk) {
        if (counter) ++(*counter);
        auto deltaField = [](float stg, float &com) -> float {
            if (std::isnan(stg) || stg == com) {
                return NAN; // Unchanged or unstaged -> QuartzCore emits NaN in swap packet!
            }
            com = stg;
            return stg;
        };
        pendingSwapDelta.sdr         = deltaField(staged.sdr, committed.sdr);
        pendingSwapDelta.swapBrt     = deltaField(staged.swapBrt, committed.swapBrt);
        pendingSwapDelta.filtBrt     = deltaField(staged.filtBrt, committed.filtBrt);
        pendingSwapDelta.digBrt      = deltaField(staged.digBrt, committed.digBrt);
        pendingSwapDelta.maxBrt      = deltaField(staged.maxBrt, committed.maxBrt);
        pendingSwapDelta.limit       = deltaField(staged.limit, committed.limit);
        pendingSwapDelta.indBrt      = deltaField(staged.indBrt, committed.indBrt);
        pendingSwapDelta.indLim      = deltaField(staged.indLim, committed.indLim);
        pendingSwapDelta.ambLux      = deltaField(staged.ambLux, committed.ambLux);
        pendingSwapDelta.filtAmb     = deltaField(staged.filtAmb, committed.filtAmb);
        pendingSwapDelta.lowAmbStr   = deltaField(staged.lowAmbStr, committed.lowAmbStr);
        pendingSwapDelta.highAmbStr  = deltaField(staged.highAmbStr, committed.highAmbStr);
        pendingSwapDelta.contrastPres = deltaField(staged.contrastPres, committed.contrastPres);
        pendingSwapDelta.contrastEnh = deltaField(staged.contrastEnh, committed.contrastEnh);
        if (!std::isnan(staged.potHeadroom)) committed.potHeadroom = staged.potHeadroom;
        if (!std::isnan(staged.headroom)) committed.headroom = staged.headroom;
        committed.whitePoint0 = staged.whitePoint0;
        hasPendingSwapPacket = true;
        const float keepWp = committed.whitePoint0;
        staged = CaBrightnessPacket{}; // Resets all staged scalar fields back to NaN!
        staged.whitePoint0 = keepWp;
        if (blk) blk();
    }

    // Direct-C++ CARenderServer white-point ramp commit (bypasses ALL ObjC commitBrightness* selectors!):
    void simulateDirectCppWhitePointCommit(float newWhitePoint0) {
        staged.whitePoint0 = newWhitePoint0;
        applyDeltaCommitToSwapPacket(&directCppWhitePointCommits, nullptr);
    }

    void simulateDirectCppPartialWipe(float newLimit, float newAmbient) {
        committed = CaBrightnessPacket{};
        if (!std::isnan(newLimit)) committed.limit = newLimit;
        if (!std::isnan(newAmbient)) committed.ambLux = newAmbient;
        pendingSwapDelta = committed;
        hasPendingSwapPacket = true;
        staged = CaBrightnessPacket{};
    }

    void simulateIomfbSwap() {
        ++swapCount;
        const CaBrightnessPacket &pkt = hasPendingSwapPacket ? pendingSwapDelta : committed;
        if (std::isnan(pkt.swapBrt)) ++swapBrightnessNanLines;
        // Check all 8 logged swap fields: sdr, swapBrt, limit, indBrt, indLim, ambLux, filtAmb, contrastEnh
        if (std::isnan(pkt.sdr) || std::isnan(pkt.swapBrt) || std::isnan(pkt.limit) ||
            std::isnan(pkt.indBrt) || std::isnan(pkt.indLim) || std::isnan(pkt.ambLux) ||
            std::isnan(pkt.filtAmb) || std::isnan(pkt.contrastEnh)) {
            ++swapAny8FieldNanLines;
        }
        hasPendingSwapPacket = false;
    }
};

struct SimSwizzledClassSlot {
    uintptr_t clsBits = 0u;
    std::unordered_map<std::string, std::function<float(const SimDisplayInstance *)>> rawGetters;
};
static constexpr uint32_t kMaxSimSwizzledClasses = 32u;
static SimSwizzledClassSlot gSimSwizzledClasses[kMaxSimSwizzledClasses];
static uint32_t gSimSwizzledClassCount = 0u;
static std::vector<SimObjcClass *> gSimRuntimeClassList;
static std::vector<SimDisplayInstance *> gSimRunningDisplays;
static SimObjcClass *gSimBaseDisplayClass = nullptr;

static bool sim_class_inherits_from(const SimObjcClass *cls, const SimObjcClass *base) {
    for (const SimObjcClass *c = cls; c != nullptr; c = c->superCls) {
        if (c == base) return true;
    }
    return false;
}

static double lookup_last_field(const SimDisplayInstance *d, uint32_t bit, double defVal) {
    const uintptr_t key = reinterpret_cast<uintptr_t>(d);
    std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
    const auto it = nm_v2_committed_brt().find(key);
    if (it == nm_v2_committed_brt().end() || (it->second.everSetMask & bit) == 0u) return defVal;
    const auto &st = it->second;
    switch (bit) {
        case kNmV2BrtBitSdr: return st.lastSdr;
        case kNmV2BrtBitBrt: return st.lastBrt;
        case kNmV2BrtBitFiltBrt: return st.lastFilt;
        case kNmV2BrtBitDigBrt: return st.lastDig;
        case kNmV2BrtBitMaxBrt: return st.lastMax;
        case kNmV2BrtBitBrtLim: return st.lastLim;
        case kNmV2BrtBitIndBrt: return st.lastInd;
        case kNmV2BrtBitIndBrtLim: return st.lastIndLim;
        case kNmV2BrtBitAmb: return st.lastAmb;
        case kNmV2BrtBitFiltAmb: return st.lastFiltAmb;
        case kNmV2BrtBitLowAmbStr: return st.lastLowAmbStr;
        case kNmV2BrtBitHighAmbStr: return st.lastHighAmbStr;
        case kNmV2BrtBitContrastPres: return st.lastContrastPres;
        case kNmV2BrtBitContrastEnh: return st.lastContrastEnh;
        default: return defVal;
    }
}

static void note_staged_field(const SimDisplayInstance *d, uint32_t bit, double val) {
    if (!d || bit == 0u || !std::isfinite(val)) return;
    const uintptr_t key = reinterpret_cast<uintptr_t>(d);
    std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
    auto &st = nm_v2_committed_brt()[key];
    st.stagedMask |= bit;
    st.everSetMask |= bit;
    switch (bit) {
        case kNmV2BrtBitSdr: st.lastSdr = val; break;
        case kNmV2BrtBitBrt: st.lastBrt = val; break;
        case kNmV2BrtBitFiltBrt: st.lastFilt = val; break;
        case kNmV2BrtBitDigBrt: st.lastDig = val; break;
        case kNmV2BrtBitMaxBrt: if (val > 0.0) st.lastMax = val; break;
        case kNmV2BrtBitBrtLim: if (val > 0.0) st.lastLim = val; break;
        case kNmV2BrtBitIndBrt: if (val >= 0.0) st.lastInd = val; break;
        case kNmV2BrtBitIndBrtLim: if (val > 0.0) st.lastIndLim = val; break;
        case kNmV2BrtBitAmb: if (val >= 0.0) st.lastAmb = val; break;
        case kNmV2BrtBitFiltAmb: if (val >= 0.0) st.lastFiltAmb = val; break;
        case kNmV2BrtBitLowAmbStr: if (val >= 0.0) st.lastLowAmbStr = val; break;
        case kNmV2BrtBitHighAmbStr: if (val >= 0.0) st.lastHighAmbStr = val; break;
        case kNmV2BrtBitContrastPres: if (val >= 0.0) st.lastContrastPres = val; break;
        case kNmV2BrtBitContrastEnh: if (val >= 0.0) st.lastContrastEnh = val; break;
        default: break;
    }
}

static bool read_raw_getter(const SimDisplayInstance *d, const char *selName, double *outVal) {
    for (const SimObjcClass *cur = d->isa; cur != nullptr; cur = cur->superCls) {
        const uintptr_t bits = reinterpret_cast<uintptr_t>(cur);
        for (uint32_t i = 0u; i < gSimSwizzledClassCount; ++i) {
            if (gSimSwizzledClasses[i].clsBits == bits) {
                auto it = gSimSwizzledClasses[i].rawGetters.find(selName);
                if (it != gSimSwizzledClasses[i].rawGetters.end()) {
                    *outVal = static_cast<double>(it->second(d));
                    return true;
                }
            }
        }
        auto oit = cur->ownGetters.find(selName);
        if (oit != cur->ownGetters.end()) {
            *outVal = static_cast<double>(oit->second(d));
            return true;
        }
    }
    return false;
}

static void objc_call_setter(SimDisplayInstance *d, const char *selName, double val) {
    for (SimObjcClass *cur = d->isa; cur != nullptr; cur = cur->superCls) {
        auto it = cur->ownSetters.find(selName);
        if (it != cur->ownSetters.end()) {
            it->second(d, static_cast<float>(val));
            return;
        }
    }
}

static std::function<bool(SimDisplayInstance *, int *, CompletionBlock)> lookup_commit2(SimObjcClass *cls, bool force) {
    for (SimObjcClass *cur = cls; cur != nullptr; cur = cur->superCls) {
        auto fn = force ? cur->ownForceCommitWithBlock : cur->ownCommitWithBlock;
        if (fn) return fn;
    }
    return nullptr;
}

static std::function<void(SimDisplayInstance *)> lookup_update(SimObjcClass *cls) {
    for (SimObjcClass *cur = cls; cur != nullptr; cur = cur->superCls) {
        if (cur->ownUpdate) return cur->ownUpdate;
    }
    return nullptr;
}

static bool commit_display_brightness(SimDisplayInstance *d) {
    for (SimObjcClass *cur = d->isa; cur != nullptr; cur = cur->superCls) {
        if (cur->ownForceCommitWithBlock) {
            int err = 0;
            return cur->ownForceCommitWithBlock(d, &err, nullptr) && err == 0;
        }
        if (cur->ownCommitWithBlock) {
            int err = 0;
            return cur->ownCommitWithBlock(d, &err, nullptr) && err == 0;
        }
        if (cur->ownCommit1) {
            int err = 0;
            return cur->ownCommit1(d, &err) && err == 0;
        }
    }
    return false;
}

static void ensure_class_swizzled(SimObjcClass *targetCls, SimObjcClass *baseCls);
static void clamp_one_display(SimDisplayInstance *d, SimObjcClass *baseCls, bool allowCommit = true);

static bool swizzled_commit_ex(SimDisplayInstance *selfObj,
                               SimObjcClass *baseCls,
                               bool isForce,
                               const std::function<bool(int *, CompletionBlock)> &origInvoke,
                               int *err,
                               CompletionBlock blk) {
    ensure_class_swizzled(selfObj->isa, baseCls);
    if (sNmV2InSwizzledCommit > 0u) {
        int innerErr = 0;
        const bool ok = origInvoke(&innerErr, std::move(blk));
        if (err) *err = ok ? 0 : innerErr;
        return ok;
    }

    const uintptr_t key = reinterpret_cast<uintptr_t>(selfObj);
    bool alreadyBootInit = false;
    NmV2CommittedBrightnessState snap{};
    {
        std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
        alreadyBootInit = (nm_v2_latched_displays().count(key) != 0u);
        const auto it = nm_v2_committed_brt().find(key);
        if (it != nm_v2_committed_brt().end()) snap = it->second;
    }
    if (!alreadyBootInit) {
        clamp_one_display(selfObj, baseCls, false);
        std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
        const auto it = nm_v2_committed_brt().find(key);
        if (it != nm_v2_committed_brt().end()) snap = it->second;
    }

    double curSdr = 0.0, curLim = 0.0, curInd = 0.0, curAmb = 0.0, curFiltAmb = 0.0, curCe = 0.0;
    const bool hasSdr = read_raw_getter(selfObj, "SDRBrightness", &curSdr);
    const bool hasLim = read_raw_getter(selfObj, "brightnessLimit", &curLim);
    const bool hasInd = read_raw_getter(selfObj, "indicatorBrightness", &curInd);
    const bool hasAmb = read_raw_getter(selfObj, "ambient", &curAmb);
    const bool hasFiltAmb = read_raw_getter(selfObj, "filteredAmbient", &curFiltAmb);
    const bool hasCe = read_raw_getter(selfObj, "contrastEnhancer", &curCe);

    const double fallbackNits = nm_v2_resolve_fallback_nits();
    const double baseSdr = ((snap.everSetMask & kNmV2BrtBitSdr) != 0u && std::isfinite(snap.lastSdr) && snap.lastSdr >= 0.0)
        ? snap.lastSdr : fallbackNits;
    const double effSdr = ((snap.stagedMask & kNmV2BrtBitSdr) != 0u)
        ? snap.lastSdr
        : (hasSdr ? ((!std::isfinite(curSdr) || curSdr < 0.0)
                         ? baseSdr
                         : ((snap.committed && snap.hasSdr && std::isfinite(snap.sdr) && std::fabs(curSdr - snap.sdr) <= 1e-2)
                                ? snap.sdr : curSdr))
                  : baseSdr);
    const double saneMax = (std::isfinite(snap.lastMax) && snap.lastMax > 0.0) ? snap.lastMax : 500.0;
    const double saneLim = (std::isfinite(snap.lastLim) && snap.lastLim > 0.0) ? snap.lastLim : 500.0;
    const double effLim = ((snap.stagedMask & kNmV2BrtBitBrtLim) != 0u)
        ? snap.lastLim
        : (hasLim ? ((!std::isfinite(curLim) || curLim <= 0.0)
                         ? saneLim
                         : ((snap.committed && snap.hasLim && std::isfinite(snap.lim) && std::fabs(curLim - snap.lim) <= 1e-2)
                                ? snap.lim : curLim))
                  : saneLim);
    const double saneInd = (std::isfinite(snap.lastInd) && snap.lastInd >= 0.0) ? snap.lastInd : 0.0;
    const double effInd = ((snap.stagedMask & kNmV2BrtBitIndBrt) != 0u)
        ? snap.lastInd
        : ((hasInd && std::isfinite(curInd) && curInd >= 0.0)
               ? ((std::fabs(curInd - saneInd) <= 1e-2) ? saneInd : curInd)
               : saneInd);
    const double saneIndLim = (std::isfinite(snap.lastIndLim) && snap.lastIndLim > 0.0) ? snap.lastIndLim : 500.0;
    const double saneAmb = ((snap.everSetMask & kNmV2BrtBitAmb) != 0u && std::isfinite(snap.lastAmb) && snap.lastAmb >= 0.0)
        ? snap.lastAmb : 100.0;
    const double effAmb = ((snap.stagedMask & kNmV2BrtBitAmb) != 0u)
        ? snap.lastAmb
        : ((hasAmb && std::isfinite(curAmb) && curAmb >= 0.0)
               ? ((snap.committed && snap.hasAmb && std::isfinite(snap.amb) && std::fabs(curAmb - snap.amb) <= 1e-2)
                      ? snap.amb : curAmb)
               : saneAmb);
    const double saneFiltAmb = ((snap.stagedMask & kNmV2BrtBitAmb) != 0u)
        ? snap.lastAmb
        : (((snap.everSetMask & kNmV2BrtBitFiltAmb) != 0u && std::isfinite(snap.lastFiltAmb) && snap.lastFiltAmb >= 0.0)
               ? snap.lastFiltAmb : effAmb);
    const double effFiltAmb = ((snap.stagedMask & kNmV2BrtBitFiltAmb) != 0u)
        ? snap.lastFiltAmb
        : ((hasFiltAmb && std::isfinite(curFiltAmb) && curFiltAmb >= 0.0)
               ? ((std::fabs(curFiltAmb - saneFiltAmb) <= 1e-2) ? saneFiltAmb : curFiltAmb)
               : saneFiltAmb);
    const double saneCe = ((snap.everSetMask & kNmV2BrtBitContrastEnh) != 0u && std::isfinite(snap.lastContrastEnh) && snap.lastContrastEnh >= 0.0)
        ? snap.lastContrastEnh : 0.0;
    const double effCe = ((snap.stagedMask & kNmV2BrtBitContrastEnh) != 0u)
        ? snap.lastContrastEnh
        : ((hasCe && std::isfinite(curCe) && curCe >= 0.0)
               ? ((snap.committed && snap.hasCe && std::isfinite(snap.ce) && std::fabs(curCe - snap.ce) <= 1e-2)
                      ? snap.ce : curCe)
               : saneCe);

    const bool skipAmbFirstBoot = (!alreadyBootInit && hasAmb && std::isfinite(curAmb) && curAmb >= 0.0);
    {
        NmV2ScopedInternalRestage _restageScope;
        if (hasSdr ? (!std::isfinite(curSdr) || curSdr < 0.0) : ((snap.stagedMask & kNmV2BrtBitSdr) == 0u)) {
            objc_call_setter(selfObj, "setSDRBrightness:", effSdr);
        }
        objc_call_setter(selfObj, "setBrightness:", effSdr);
        objc_call_setter(selfObj, "setFilteredBrightness:", effSdr);
        objc_call_setter(selfObj, "setDigitalBrightness:", effSdr);
        if ((snap.stagedMask & kNmV2BrtBitMaxBrt) == 0u) objc_call_setter(selfObj, "setMaximumBrightness:", saneMax);
        if (hasLim ? (!std::isfinite(curLim) || curLim <= 0.0) : ((snap.stagedMask & kNmV2BrtBitBrtLim) == 0u)) {
            objc_call_setter(selfObj, "setBrightnessLimit:", effLim);
        }
        if (hasInd ? (!std::isfinite(curInd) || curInd < 0.0) : ((snap.stagedMask & kNmV2BrtBitIndBrt) == 0u)) {
            objc_call_setter(selfObj, "setIndicatorBrightness:", effInd);
        }
        if ((snap.stagedMask & kNmV2BrtBitIndBrtLim) == 0u) objc_call_setter(selfObj, "setIndicatorBrightnessLimit:", saneIndLim);
        if (hasAmb) {
            if (!std::isfinite(curAmb) || curAmb < 0.0) objc_call_setter(selfObj, "setAmbient:", effAmb);
        } else if ((snap.stagedMask & kNmV2BrtBitAmb) == 0u) {
            objc_call_setter(selfObj, "setAmbient:", effAmb);
        }
        if (hasFiltAmb ? (!std::isfinite(curFiltAmb) || curFiltAmb < 0.0) : ((snap.stagedMask & kNmV2BrtBitFiltAmb) == 0u)) {
            objc_call_setter(selfObj, "setFilteredAmbient:", effFiltAmb);
        }
        objc_call_setter(selfObj, "setPotentialHeadroom:", 1.0);
        objc_call_setter(selfObj, "setHeadroom:", 1.0);
        objc_call_setter(selfObj, "setLowAmbientStrength:", 0.0);
        objc_call_setter(selfObj, "setHighAmbientStrength:", 0.0);
        objc_call_setter(selfObj, "setContrastPreservation:", 0.0);
        objc_call_setter(selfObj, "setContrastEnhancer:", effCe);
    }

    const bool rawAnyInvalid =
        (hasSdr && (!std::isfinite(curSdr) || curSdr < 0.0)) ||
        (hasLim && (!std::isfinite(curLim) || curLim <= 0.0)) ||
        (hasInd && (!std::isfinite(curInd) || curInd < 0.0)) ||
        (hasAmb && (!std::isfinite(curAmb) || curAmb < 0.0)) ||
        (hasCe && (!std::isfinite(curCe) || curCe < 0.0));

    auto sameField = [](bool hasA, double a, bool hasB, double b) {
        if (hasA != hasB) return false;
        if (!hasA) return true;
        return std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) <= 1e-2;
    };
    if (!isForce && !blk && sNmV2InSelfHealCommit == 0u && !rawAnyInvalid &&
        sNmV2InBeginExternalUpdate > 0u && alreadyBootInit && snap.committed && snap.stagedMask == 0u &&
        sameField(hasSdr, effSdr, snap.hasSdr, snap.sdr) &&
        sameField(hasLim, effLim, snap.hasLim, snap.lim)) {
        if (err) *err = 0;
        return true;
    }

    const uint32_t commitSlot = snap.hasPrevCommitFloats
        ? ((snap.prestageParity + 1u) % kNmV2PrestageUlpCycle)
        : 0u;
    const float commitSdrF = nm_v2_step_distinct_ulp_float(
        effSdr, 0.0, commitSlot, snap.hasPrevCommitFloats, snap.prevSdrF,
        hasSdr && (snap.stagedMask & kNmV2BrtBitSdr) == 0u && snap.hasPrevCommitFloats, curSdr);
    const float commitMaxF = nm_v2_step_distinct_ulp_float(
        saneMax, 1.0, commitSlot, snap.hasPrevCommitFloats, snap.prevMaxF);
    const float commitLimF = nm_v2_step_distinct_ulp_float(
        effLim, 1.0, commitSlot, snap.hasPrevCommitFloats, snap.prevLimF,
        hasLim && (snap.stagedMask & kNmV2BrtBitBrtLim) == 0u && snap.hasPrevCommitFloats, curLim);
    const float commitIndF = nm_v2_step_distinct_ulp_float(
        effInd, 0.0, commitSlot, snap.hasPrevCommitFloats, snap.prevIndF,
        hasInd && (snap.stagedMask & kNmV2BrtBitIndBrt) == 0u && snap.hasPrevCommitFloats, curInd);
    const float commitIndLimF = nm_v2_step_distinct_ulp_float(
        saneIndLim, 1.0, commitSlot, snap.hasPrevCommitFloats, snap.prevIndLimF);
    const float commitAmbF = nm_v2_step_distinct_ulp_float(
        effAmb, 0.0, commitSlot, snap.hasPrevCommitFloats, snap.prevAmbF,
        hasAmb && (snap.stagedMask & kNmV2BrtBitAmb) == 0u && snap.hasPrevCommitFloats, curAmb);
    const float commitFiltAmbF = nm_v2_step_distinct_ulp_float(
        effFiltAmb, 0.0, commitSlot, snap.hasPrevCommitFloats, snap.prevFiltAmbF,
        hasFiltAmb && (snap.stagedMask & kNmV2BrtBitFiltAmb) == 0u && snap.hasPrevCommitFloats, curFiltAmb);
    const float commitLowAmbF = nm_v2_step_distinct_ulp_float(0.0, 0.0, commitSlot, snap.hasPrevCommitFloats, snap.prevLowAmbF);
    const float commitHighAmbF = nm_v2_step_distinct_ulp_float(0.0, 0.0, commitSlot, snap.hasPrevCommitFloats, snap.prevHighAmbF);
    const float commitContrastPresF = nm_v2_step_distinct_ulp_float(0.0, 0.0, commitSlot, snap.hasPrevCommitFloats, snap.prevContrastPresF);
    const float commitCeF = nm_v2_step_distinct_ulp_float(
        effCe, 0.0, commitSlot, snap.hasPrevCommitFloats, snap.prevContrastEnhF,
        hasCe && (snap.stagedMask & kNmV2BrtBitContrastEnh) == 0u && snap.hasPrevCommitFloats, curCe);
    if (snap.hasPrevCommitFloats) {
        NmV2ScopedInternalRestage _ditherScope;
        objc_call_setter(selfObj, "setSDRBrightness:", commitSdrF);
        objc_call_setter(selfObj, "setBrightness:", commitSdrF);
        objc_call_setter(selfObj, "setFilteredBrightness:", commitSdrF);
        objc_call_setter(selfObj, "setDigitalBrightness:", commitSdrF);
        objc_call_setter(selfObj, "setMaximumBrightness:", commitMaxF);
        objc_call_setter(selfObj, "setBrightnessLimit:", commitLimF);
        objc_call_setter(selfObj, "setIndicatorBrightness:", commitIndF);
        objc_call_setter(selfObj, "setIndicatorBrightnessLimit:", commitIndLimF);
        if (!skipAmbFirstBoot) {
            objc_call_setter(selfObj, "setAmbient:", commitAmbF);
        }
        objc_call_setter(selfObj, "setFilteredAmbient:", commitFiltAmbF);
        objc_call_setter(selfObj, "setLowAmbientStrength:", commitLowAmbF);
        objc_call_setter(selfObj, "setHighAmbientStrength:", commitHighAmbF);
        objc_call_setter(selfObj, "setContrastPreservation:", commitContrastPresF);
        objc_call_setter(selfObj, "setContrastEnhancer:", commitCeF);
    }

    int localErr = 0;
    bool ok = false;
    {
        NmV2ScopedSwizzledCommitDepth _commitScope;
        ok = origInvoke(&localErr, std::move(blk));
    }

    const uint64_t doneUs = gFakeClockUs.load(std::memory_order_relaxed);
    const uint32_t rearmSlot = (commitSlot + 1u) % kNmV2PrestageUlpCycle;
    if (ok) {
        const float rearmSdrF = nm_v2_step_distinct_ulp_float(effSdr, 0.0, rearmSlot, true, commitSdrF);
        const float rearmMaxF = nm_v2_step_distinct_ulp_float(saneMax, 1.0, rearmSlot, true, commitMaxF);
        const float rearmLimF = nm_v2_step_distinct_ulp_float(effLim, 1.0, rearmSlot, true, commitLimF);
        const float rearmIndF = nm_v2_step_distinct_ulp_float(effInd, 0.0, rearmSlot, true, commitIndF);
        const float rearmIndLimF = nm_v2_step_distinct_ulp_float(saneIndLim, 1.0, rearmSlot, true, commitIndLimF);
        const float rearmAmbF = nm_v2_step_distinct_ulp_float(effAmb, 0.0, rearmSlot, true, commitAmbF);
        const float rearmFiltAmbF = nm_v2_step_distinct_ulp_float(effFiltAmb, 0.0, rearmSlot, true, commitFiltAmbF);
        const float rearmLowAmbF = nm_v2_step_distinct_ulp_float(0.0, 0.0, rearmSlot, true, commitLowAmbF);
        const float rearmHighAmbF = nm_v2_step_distinct_ulp_float(0.0, 0.0, rearmSlot, true, commitHighAmbF);
        const float rearmContrastPresF = nm_v2_step_distinct_ulp_float(0.0, 0.0, rearmSlot, true, commitContrastPresF);
        const float rearmCeF = nm_v2_step_distinct_ulp_float(effCe, 0.0, rearmSlot, true, commitCeF);
        NmV2ScopedInternalRestage _rearmScope;
        objc_call_setter(selfObj, "setPotentialHeadroom:", 1.0);
        objc_call_setter(selfObj, "setHeadroom:", 1.0);
        objc_call_setter(selfObj, "setSDRBrightness:", rearmSdrF);
        objc_call_setter(selfObj, "setBrightness:", rearmSdrF);
        objc_call_setter(selfObj, "setFilteredBrightness:", rearmSdrF);
        objc_call_setter(selfObj, "setDigitalBrightness:", rearmSdrF);
        objc_call_setter(selfObj, "setMaximumBrightness:", rearmMaxF);
        objc_call_setter(selfObj, "setBrightnessLimit:", rearmLimF);
        objc_call_setter(selfObj, "setIndicatorBrightness:", rearmIndF);
        objc_call_setter(selfObj, "setIndicatorBrightnessLimit:", rearmIndLimF);
        if (!skipAmbFirstBoot) {
            objc_call_setter(selfObj, "setAmbient:", rearmAmbF);
        }
        objc_call_setter(selfObj, "setFilteredAmbient:", rearmFiltAmbF);
        objc_call_setter(selfObj, "setLowAmbientStrength:", rearmLowAmbF);
        objc_call_setter(selfObj, "setHighAmbientStrength:", rearmHighAmbF);
        objc_call_setter(selfObj, "setContrastPreservation:", rearmContrastPresF);
        objc_call_setter(selfObj, "setContrastEnhancer:", rearmCeF);
    }
    {
        std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
        auto &st = nm_v2_committed_brt()[key];
        st.stagedMask = 0u;
        if (ok) {
            if (std::isfinite(effSdr) && effSdr > 1e-3) {
                gNmV2WsLastGoodNits.store(effSdr, std::memory_order_relaxed);
            }
            nm_v2_latched_displays().insert(key);
            gNmV2WsAnyDisplayLatched.store(true, std::memory_order_release);
            st.committed = true;
            if (st.firstSeenTick == 0ULL) st.firstSeenTick = doneUs;
            st.lastCommitTick = doneUs;
            st.prestageParity = rearmSlot;
            st.hasSdr = hasSdr; st.sdr = effSdr;
            st.hasLim = hasLim; st.lim = effLim;
            st.hasAmb = hasAmb; st.amb = effAmb;
            st.hasCe = hasCe; st.ce = effCe;
            st.hasPrevCommitFloats = true;
            st.prevSdrF = commitSdrF;
            st.prevMaxF = commitMaxF;
            st.prevLimF = commitLimF;
            st.prevIndF = commitIndF;
            st.prevIndLimF = commitIndLimF;
            st.prevAmbF = commitAmbF;
            st.prevFiltAmbF = commitFiltAmbF;
            st.prevLowAmbF = commitLowAmbF;
            st.prevHighAmbF = commitHighAmbF;
            st.prevContrastPresF = commitContrastPresF;
            st.prevContrastEnhF = commitCeF;
        }
    }
    if (err) *err = ok ? 0 : localErr;
    return ok;
}

static void clamp_one_display(SimDisplayInstance *d, SimObjcClass *baseCls, bool allowCommit) {
    if (!d || !baseCls || !sim_class_inherits_from(d->isa, baseCls)) return;
    if (sNmV2InSwizzledCommit > 0u) return;
    ensure_class_swizzled(d->isa, baseCls);

    const uint64_t nowUs = gFakeClockUs.load(std::memory_order_relaxed);
    const uintptr_t key = reinterpret_cast<uintptr_t>(d);
    bool alreadyLatched = false;
    uint32_t prestageSlot = 0u;
    NmV2CommittedBrightnessState snap{};
    {
        std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
        alreadyLatched = (nm_v2_latched_displays().count(key) != 0u);
        auto &st = nm_v2_committed_brt()[key];
        if (st.firstSeenTick == 0ULL) st.firstSeenTick = nowUs;
        if (alreadyLatched && st.stagedMask == 0u) {
            st.prestageParity = (st.prestageParity + 1u) % kNmV2PrestageUlpCycle;
        }
        prestageSlot = st.prestageParity;
        snap = st;
    }

    double curSdr = 0.0, curLim = 0.0, curInd = 0.0, curAmb = 0.0, curFiltAmb = 0.0, curCe = 0.0;
    const bool hasSdr = read_raw_getter(d, "SDRBrightness", &curSdr);
    const bool hasLim = read_raw_getter(d, "brightnessLimit", &curLim);
    const bool hasInd = read_raw_getter(d, "indicatorBrightness", &curInd);
    const bool hasAmb = read_raw_getter(d, "ambient", &curAmb);
    const bool hasFiltAmb = read_raw_getter(d, "filteredAmbient", &curFiltAmb);
    const bool hasCe = read_raw_getter(d, "contrastEnhancer", &curCe);

    bool externalCppDirty = false;
    {
        std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
        auto &st = nm_v2_committed_brt()[key];
        if (hasSdr && std::isfinite(curSdr) && curSdr > 1e-3 && (snap.stagedMask & kNmV2BrtBitSdr) == 0u) {
            if (!snap.committed || !snap.hasSdr || std::fabs(curSdr - snap.sdr) > 1e-2) {
                if (snap.committed && snap.hasSdr) externalCppDirty = true;
                st.lastSdr = curSdr; st.everSetMask |= kNmV2BrtBitSdr;
                snap.lastSdr = curSdr; snap.everSetMask |= kNmV2BrtBitSdr;
            }
        }
        if (hasLim && std::isfinite(curLim) && curLim > 1e-3 && (snap.stagedMask & kNmV2BrtBitBrtLim) == 0u) {
            if (!snap.committed || !snap.hasLim || std::fabs(curLim - snap.lim) > 1e-2) {
                if (snap.committed && snap.hasLim) externalCppDirty = true;
                st.lastLim = curLim; st.everSetMask |= kNmV2BrtBitBrtLim;
                snap.lastLim = curLim; snap.everSetMask |= kNmV2BrtBitBrtLim;
            }
        }
        if (hasAmb && std::isfinite(curAmb) && curAmb > 1e-3 && (snap.stagedMask & kNmV2BrtBitAmb) == 0u) {
            if (!snap.committed || !snap.hasAmb || std::fabs(curAmb - snap.amb) > 1e-2) {
                if (snap.committed && snap.hasAmb) externalCppDirty = true;
                st.lastAmb = curAmb; st.everSetMask |= kNmV2BrtBitAmb;
                snap.lastAmb = curAmb; snap.everSetMask |= kNmV2BrtBitAmb;
            }
        }
    }

    const bool anyRawGetterInvalid =
        (hasSdr && (!std::isfinite(curSdr) || curSdr < 0.0)) ||
        (hasLim && (!std::isfinite(curLim) || curLim <= 0.0)) ||
        (hasInd && (!std::isfinite(curInd) || curInd < 0.0)) ||
        (hasAmb && (!std::isfinite(curAmb) || curAmb < 0.0)) ||
        (hasCe && (!std::isfinite(curCe) || curCe < 0.0));

    double fallbackNits = nm_v2_resolve_fallback_nits();
    const bool curSdrMatchesCommitted = (snap.committed && snap.hasSdr && std::isfinite(snap.sdr) &&
                                         hasSdr && std::isfinite(curSdr) && std::fabs(curSdr - snap.sdr) <= 1e-2);
    if (curSdrMatchesCommitted) {
        fallbackNits = snap.sdr;
    } else if (hasSdr && std::isfinite(curSdr) && curSdr > 1e-3) {
        gNmV2WsLastGoodNits.store(curSdr, std::memory_order_relaxed);
        fallbackNits = curSdr;
    } else if ((snap.everSetMask & kNmV2BrtBitSdr) != 0u && std::isfinite(snap.lastSdr) && snap.lastSdr >= 0.0) {
        fallbackNits = snap.lastSdr;
    }
    const double saneNits = curSdrMatchesCommitted
        ? snap.sdr
        : ((hasSdr && std::isfinite(curSdr) && curSdr >= 0.0) ? (curSdr > 1e-3 ? curSdr : fallbackNits) : fallbackNits);
    const double saneMax = (std::isfinite(snap.lastMax) && snap.lastMax > 0.0) ? snap.lastMax : 500.0;
    const double baseLim = (snap.committed && snap.hasLim && std::isfinite(snap.lim) && snap.lim > 0.0)
        ? snap.lim : ((std::isfinite(snap.lastLim) && snap.lastLim > 0.0) ? snap.lastLim : 500.0);
    const double saneLim = (hasLim && std::isfinite(curLim) && curLim > 1e-3)
        ? ((std::fabs(curLim - baseLim) <= 1e-2) ? baseLim : curLim) : baseLim;
    const double baseInd = (std::isfinite(snap.lastInd) && snap.lastInd >= 0.0) ? snap.lastInd : 0.0;
    const double saneInd = (hasInd && std::isfinite(curInd) && curInd >= 0.0)
        ? ((std::fabs(curInd - baseInd) <= 1e-2) ? baseInd : curInd) : baseInd;
    const double saneIndLim = (std::isfinite(snap.lastIndLim) && snap.lastIndLim > 0.0) ? snap.lastIndLim : 500.0;
    const double bootAmb = ((snap.everSetMask & kNmV2BrtBitAmb) != 0u && std::isfinite(snap.lastAmb) && snap.lastAmb >= 0.0)
        ? snap.lastAmb : 100.0;
    const double baseAmb = (snap.committed && snap.hasAmb && std::isfinite(snap.amb) && snap.amb >= 0.0)
        ? snap.amb : bootAmb;
    const double saneAmb = (hasAmb && std::isfinite(curAmb) && curAmb >= 0.0)
        ? ((std::fabs(curAmb - baseAmb) <= 1e-2) ? baseAmb : curAmb) : bootAmb;
    const double bootFiltAmb = ((snap.everSetMask & kNmV2BrtBitFiltAmb) != 0u && std::isfinite(snap.lastFiltAmb) && snap.lastFiltAmb >= 0.0)
        ? snap.lastFiltAmb : saneAmb;
    const double saneFiltAmb = (hasFiltAmb && std::isfinite(curFiltAmb) && curFiltAmb >= 0.0)
        ? ((std::fabs(curFiltAmb - bootFiltAmb) <= 1e-2) ? bootFiltAmb : curFiltAmb) : bootFiltAmb;
    const double baseCe = (snap.committed && snap.hasCe && std::isfinite(snap.ce) && snap.ce >= 0.0)
        ? snap.ce : 0.0;
    const double saneCe = (hasCe && std::isfinite(curCe) && curCe >= 0.0)
        ? ((std::fabs(curCe - baseCe) <= 1e-2) ? baseCe : curCe) : baseCe;

    const bool fullPrestage = (snap.stagedMask == 0u);
    const bool skipAmbPreLatch = (!alreadyLatched && hasAmb && std::isfinite(curAmb) && curAmb >= 0.0);
    const float preSdrF = nm_v2_step_distinct_ulp_float(
        saneNits, 0.0, prestageSlot, false, -1.0f,
        alreadyLatched && hasSdr && (snap.stagedMask & kNmV2BrtBitSdr) == 0u, curSdr);
    const float preMaxF = nm_v2_step_distinct_ulp_float(saneMax, 1.0, prestageSlot);
    const float preLimF = nm_v2_step_distinct_ulp_float(
        saneLim, 1.0, prestageSlot, false, -1.0f,
        alreadyLatched && hasLim && (snap.stagedMask & kNmV2BrtBitBrtLim) == 0u, curLim);
    const float preIndF = nm_v2_step_distinct_ulp_float(
        saneInd, 0.0, prestageSlot, false, -1.0f,
        alreadyLatched && hasInd && (snap.stagedMask & kNmV2BrtBitIndBrt) == 0u, curInd);
    const float preIndLimF = nm_v2_step_distinct_ulp_float(saneIndLim, 1.0, prestageSlot);
    const float preAmbF = nm_v2_step_distinct_ulp_float(
        saneAmb, 0.0, prestageSlot, false, -1.0f,
        alreadyLatched && hasAmb && (snap.stagedMask & kNmV2BrtBitAmb) == 0u, curAmb);
    const float preFiltAmbF = nm_v2_step_distinct_ulp_float(
        saneFiltAmb, 0.0, prestageSlot, false, -1.0f,
        alreadyLatched && hasFiltAmb && (snap.stagedMask & kNmV2BrtBitFiltAmb) == 0u, curFiltAmb);
    const float preLowStrF = nm_v2_step_distinct_ulp_float(0.0, 0.0, prestageSlot);
    const float preHighStrF = nm_v2_step_distinct_ulp_float(0.0, 0.0, prestageSlot);
    const float preContrastPresF = nm_v2_step_distinct_ulp_float(0.0, 0.0, prestageSlot);
    const float preCeF = nm_v2_step_distinct_ulp_float(
        saneCe, 0.0, prestageSlot, false, -1.0f,
        alreadyLatched && hasCe && (snap.stagedMask & kNmV2BrtBitContrastEnh) == 0u, curCe);

    {
        NmV2ScopedInternalRestage _bootRestageScope;
        objc_call_setter(d, "setPotentialHeadroom:", 1.0);
        objc_call_setter(d, "setHeadroom:", 1.0);
        if (fullPrestage || ((snap.stagedMask & kNmV2BrtBitSdr) == 0u && (!hasSdr || !std::isfinite(curSdr) || curSdr < 0.0))) {
            objc_call_setter(d, "setSDRBrightness:", preSdrF);
        }
        if (fullPrestage || (snap.stagedMask & kNmV2BrtBitBrt) == 0u) objc_call_setter(d, "setBrightness:", preSdrF);
        if (fullPrestage || (snap.stagedMask & kNmV2BrtBitFiltBrt) == 0u) objc_call_setter(d, "setFilteredBrightness:", preSdrF);
        if (fullPrestage || (snap.stagedMask & kNmV2BrtBitDigBrt) == 0u) objc_call_setter(d, "setDigitalBrightness:", preSdrF);
        if (fullPrestage || (snap.stagedMask & kNmV2BrtBitMaxBrt) == 0u) objc_call_setter(d, "setMaximumBrightness:", preMaxF);
        if (fullPrestage || ((snap.stagedMask & kNmV2BrtBitBrtLim) == 0u && (!hasLim || !std::isfinite(curLim) || curLim <= 0.0))) {
            objc_call_setter(d, "setBrightnessLimit:", preLimF);
        }
        if (fullPrestage || ((snap.stagedMask & kNmV2BrtBitIndBrt) == 0u && (!hasInd || !std::isfinite(curInd) || curInd < 0.0))) {
            objc_call_setter(d, "setIndicatorBrightness:", preIndF);
        }
        if (fullPrestage || (snap.stagedMask & kNmV2BrtBitIndBrtLim) == 0u) objc_call_setter(d, "setIndicatorBrightnessLimit:", preIndLimF);
        if (!skipAmbPreLatch &&
            (fullPrestage || (hasAmb ? !(std::isfinite(curAmb) && curAmb >= 0.0) : ((snap.stagedMask & kNmV2BrtBitAmb) == 0u)))) {
            objc_call_setter(d, "setAmbient:", preAmbF);
        }
        if (fullPrestage || ((snap.stagedMask & kNmV2BrtBitFiltAmb) == 0u)) {
            objc_call_setter(d, "setFilteredAmbient:", preFiltAmbF);
        }
        if (fullPrestage) {
            objc_call_setter(d, "setLowAmbientStrength:", preLowStrF);
            objc_call_setter(d, "setHighAmbientStrength:", preHighStrF);
            objc_call_setter(d, "setContrastPreservation:", preContrastPresF);
        }
        if (fullPrestage || !alreadyLatched || !hasCe || !std::isfinite(curCe) || curCe < 0.0) {
            objc_call_setter(d, "setContrastEnhancer:", preCeF);
        }
    }

    if (allowCommit && !alreadyLatched && commit_display_brightness(d)) {
        std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
        nm_v2_latched_displays().insert(key);
        gNmV2WsAnyDisplayLatched.store(true, std::memory_order_release);
        nm_v2_committed_brt()[key].lastCommitTick = nowUs;
        return;
    }

    if (!allowCommit || !alreadyLatched) return;

    const uint64_t sinceLastUs = (nowUs >= snap.lastCommitTick) ? (nowUs - snap.lastCommitTick) : 0ULL;
    const uint64_t sinceFirstUs = (nowUs >= snap.firstSeenTick) ? (nowUs - snap.firstSeenTick) : 0ULL;
    const bool updateNeedsHeal = (sNmV2InDisplayUpdateHook > 0u) && (!hasSdr && sinceLastUs >= 40000ULL);
    const bool writeOnlyHeartbeatHeal = (!hasSdr) &&
        ((sinceFirstUs <= 20000000ULL) ? (sinceLastUs >= 80000ULL) : (sinceLastUs >= 500000ULL));

    if (anyRawGetterInvalid || externalCppDirty || updateNeedsHeal || writeOnlyHeartbeatHeal) {
        NmV2ScopedSelfHealCommit _healScope;
        if (commit_display_brightness(d)) {
            std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
            nm_v2_latched_displays().insert(key);
            gNmV2WsAnyDisplayLatched.store(true, std::memory_order_release);
            nm_v2_committed_brt()[key].lastCommitTick = nowUs;
        }
    }
}

// Simulates nm_v2_ws_clamp_displays_on_present() with exact 2000 us (0.002 s) throttle!
static bool simulate_ws_cmdbuf_commit_hook() {
    if (!gNmV2WsEdrLockActive.load(std::memory_order_relaxed)) return false;
    const uint64_t nowUs = gFakeClockUs.load(std::memory_order_relaxed);
    if (gNmV2WsAnyDisplayLatched.load(std::memory_order_acquire)) {
        const uint64_t nextUs = gNmV2WsNextCmdBufHealTick.load(std::memory_order_relaxed);
        if (nextUs != 0ULL && nowUs < nextUs) return false;
        gNmV2WsNextCmdBufHealTick.store(nowUs + 2000ULL, std::memory_order_relaxed);
    }
    if (gSimBaseDisplayClass) {
        for (SimDisplayInstance *d : gSimRunningDisplays) {
            if (d) clamp_one_display(d, gSimBaseDisplayClass, true);
        }
    }
    return true;
}

__attribute__((noinline)) static void swizzle_one_sim_class_on_deep_stack(SimObjcClass *targetCls,
                                                                          SimObjcClass *baseCls,
                                                                          uint32_t slotIdx) {
    volatile uint64_t canary[64];
    for (int i = 0; i < 64; ++i) canary[i] = 0xB660000000000000ULL | uint64_t(i);

    auto swizzleOwnGetter = [targetCls, slotIdx](const char *selName, double nanFallback, bool trackNits) {
        auto it = targetCls->ownGetters.find(selName);
        if (it == targetCls->ownGetters.end()) return;
        auto origFn = it->second;
        gSimSwizzledClasses[slotIdx].rawGetters[selName] = origFn;
        it->second = [origFn, nanFallback, trackNits](const SimDisplayInstance *selfObj) -> float {
            const float v = origFn(selfObj);
            if (!std::isfinite(v) || v < 0.0f) {
                return trackNits ? static_cast<float>(nm_v2_resolve_fallback_nits())
                                 : static_cast<float>(nanFallback);
            }
            if (trackNits && v > 1e-3f) gNmV2WsLastGoodNits.store(v, std::memory_order_relaxed);
            return v;
        };
    };

    auto swizzleOwnSetter = [targetCls](const char *selName,
                                        double nanFallback,
                                        double negFallback,
                                        bool trackNits,
                                        double minAllowed = 0.0) {
        auto it = targetCls->ownSetters.find(selName);
        if (it == targetCls->ownSetters.end()) return;
        const uint32_t fieldBit = nm_v2_ca_brt_field_bit(selName);
        auto origFn = it->second;
        it->second = [origFn, nanFallback, negFallback, trackNits, minAllowed, fieldBit](
                         SimDisplayInstance *selfObj, float v) {
            float clean = v;
            if (!(std::isfinite(v) && static_cast<double>(v) >= minAllowed)) {
                if (std::isnan(v)) {
                    clean = trackNits ? static_cast<float>(nm_v2_resolve_fallback_nits())
                                      : static_cast<float>(lookup_last_field(selfObj, fieldBit, nanFallback));
                } else {
                    clean = static_cast<float>(negFallback);
                }
            } else if (trackNits && v > 1e-3f && sNmV2InInternalRestage == 0u) {
                gNmV2WsLastGoodNits.store(v, std::memory_order_relaxed);
            }
            if (fieldBit != 0u && sNmV2InInternalRestage == 0u) {
                note_staged_field(selfObj, fieldBit, clean);
            }
            origFn(selfObj, clean);
        };
    };

    swizzleOwnGetter("SDRBrightness", 500.0, true);
    swizzleOwnGetter("brightnessLimit", 500.0, false);
    swizzleOwnGetter("indicatorBrightness", 0.0, false);
    swizzleOwnGetter("ambient", 100.0, false);
    swizzleOwnGetter("filteredAmbient", 100.0, false);
    swizzleOwnGetter("contrastEnhancer", 0.0, false);

    swizzleOwnSetter("setSDRBrightness:", 500.0, 0.0, true);
    swizzleOwnSetter("setBrightness:", 500.0, 0.0, true);
    swizzleOwnSetter("setFilteredBrightness:", 500.0, 0.0, true);
    swizzleOwnSetter("setDigitalBrightness:", 500.0, 0.0, true);
    swizzleOwnSetter("setMaximumBrightness:", 500.0, 0.0, false);
    swizzleOwnSetter("setBrightnessLimit:", 500.0, 0.0, false);
    swizzleOwnSetter("setIndicatorBrightnessLimit:", 500.0, 0.0, false);
    swizzleOwnSetter("setIndicatorBrightness:", 0.0, 0.0, false);
    swizzleOwnSetter("setAmbient:", 100.0, 100.0, false);
    swizzleOwnSetter("setFilteredAmbient:", 100.0, 100.0, false);
    swizzleOwnSetter("setLowAmbientStrength:", 0.0, 0.0, false);
    swizzleOwnSetter("setHighAmbientStrength:", 0.0, 0.0, false);
    swizzleOwnSetter("setContrastPreservation:", 0.0, 0.0, false);
    swizzleOwnSetter("setContrastEnhancer:", 0.0, 0.0, false, 0.0);

    if (targetCls->ownCommitWithBlock) {
        auto origC2 = targetCls->ownCommitWithBlock;
        targetCls->ownCommitWithBlock = [origC2, baseCls](SimDisplayInstance *selfObj, int *err, CompletionBlock blk) {
            return swizzled_commit_ex(
                selfObj, baseCls, false,
                [origC2, selfObj](int *e, CompletionBlock b) { return origC2(selfObj, e, std::move(b)); },
                err, std::move(blk));
        };
    }
    if (targetCls->ownForceCommitWithBlock) {
        auto origFC2 = targetCls->ownForceCommitWithBlock;
        targetCls->ownForceCommitWithBlock = [origFC2, baseCls](SimDisplayInstance *selfObj, int *err, CompletionBlock blk) {
            return swizzled_commit_ex(
                selfObj, baseCls, true,
                [origFC2, selfObj](int *e, CompletionBlock b) { return origFC2(selfObj, e, std::move(b)); },
                err, std::move(blk));
        };
    }
    if (targetCls->ownCommit1) {
        auto origC1 = targetCls->ownCommit1;
        targetCls->ownCommit1 = [origC1, baseCls](SimDisplayInstance *selfObj, int *err) {
            return swizzled_commit_ex(
                selfObj, baseCls, false,
                [origC1, selfObj](int *e, CompletionBlock) { return origC1(selfObj, e); },
                err, nullptr);
        };
    }
    if (targetCls->ownUpdate) {
        auto origUpd = targetCls->ownUpdate;
        targetCls->ownUpdate = [origUpd, baseCls](SimDisplayInstance *selfObj) {
            const bool topUpd = (sNmV2InDisplayUpdateHook == 0u);
            NmV2ScopedDisplayUpdateDepth _updScope;
            if (topUpd) clamp_one_display(selfObj, baseCls, true);
            origUpd(selfObj);
            if (topUpd) clamp_one_display(selfObj, baseCls, true);
        };
    }
    (void)canary[63];
}

static void ensure_class_swizzled(SimObjcClass *targetCls, SimObjcClass *baseCls) {
    if (!targetCls || !baseCls || !sim_class_inherits_from(targetCls, baseCls)) return;
    if (targetCls != baseCls && targetCls->superCls && sim_class_inherits_from(targetCls->superCls, baseCls)) {
        ensure_class_swizzled(targetCls->superCls, baseCls);
    }
    const uintptr_t bits = reinterpret_cast<uintptr_t>(targetCls);
    for (uint32_t i = 0u; i < gSimSwizzledClassCount; ++i) {
        if (gSimSwizzledClasses[i].clsBits == bits) return;
    }
    assert(gSimSwizzledClassCount < kMaxSimSwizzledClasses);
    const uint32_t slot = gSimSwizzledClassCount++;
    gSimSwizzledClasses[slot].clsBits = bits;
    swizzle_one_sim_class_on_deep_stack(targetCls, baseCls, slot);
}

static void swizzle_all_loaded_subclasses(SimObjcClass *baseCls) {
    ensure_class_swizzled(baseCls, baseCls);
    for (SimObjcClass *c : gSimRuntimeClassList) {
        if (c && c != baseCls && sim_class_inherits_from(c, baseCls)) {
            ensure_class_swizzled(c, baseCls);
        }
    }
}

__attribute__((noinline)) static void clobber_stack_after_init() {
    volatile uint64_t trash[128];
    for (int i = 0; i < 128; ++i) trash[i] = 0xCAFEBABEDEADBEEFULL ^ uint64_t(i);
    (void)trash[0];
}

static void populate_base_ca_display_class(SimObjcClass &cls, bool withReadableGetters, bool singleBackingMock = false) {
    cls.name = "CAWindowServerDisplay";
    cls.ownSetters["setSDRBrightness:"] = [singleBackingMock](SimDisplayInstance *s, float v) {
        s->staged.sdr = v;
        if (singleBackingMock) s->committed.sdr = v;
    };
    cls.ownSetters["setBrightness:"] = [singleBackingMock](SimDisplayInstance *s, float v) {
        s->staged.swapBrt = v;
        if (singleBackingMock) s->committed.swapBrt = v;
    };
    cls.ownSetters["setFilteredBrightness:"] = [](SimDisplayInstance *s, float v) { s->staged.filtBrt = v; };
    cls.ownSetters["setDigitalBrightness:"] = [](SimDisplayInstance *s, float v) { s->staged.digBrt = v; };
    cls.ownSetters["setMaximumBrightness:"] = [](SimDisplayInstance *s, float v) { s->staged.maxBrt = v; };
    cls.ownSetters["setBrightnessLimit:"] = [singleBackingMock](SimDisplayInstance *s, float v) {
        s->staged.limit = v;
        if (singleBackingMock) s->committed.limit = v;
    };
    cls.ownSetters["setIndicatorBrightness:"] = [singleBackingMock](SimDisplayInstance *s, float v) {
        s->staged.indBrt = v;
        if (singleBackingMock) s->committed.indBrt = v;
    };
    cls.ownSetters["setIndicatorBrightnessLimit:"] = [](SimDisplayInstance *s, float v) { s->staged.indLim = v; };
    cls.ownSetters["setAmbient:"] = [singleBackingMock](SimDisplayInstance *s, float v) {
        s->ambSetterCalls++;
        s->staged.ambLux = v;
        if (singleBackingMock) s->committed.ambLux = v;
    };
    cls.ownSetters["setFilteredAmbient:"] = [](SimDisplayInstance *s, float v) { s->staged.filtAmb = v; };
    cls.ownSetters["setPotentialHeadroom:"] = [](SimDisplayInstance *s, float v) { s->staged.potHeadroom = v; };
    cls.ownSetters["setHeadroom:"] = [](SimDisplayInstance *s, float v) { s->staged.headroom = v; };
    cls.ownSetters["setLowAmbientStrength:"] = [](SimDisplayInstance *s, float v) { s->staged.lowAmbStr = v; };
    cls.ownSetters["setHighAmbientStrength:"] = [](SimDisplayInstance *s, float v) { s->staged.highAmbStr = v; };
    cls.ownSetters["setContrastPreservation:"] = [](SimDisplayInstance *s, float v) { s->staged.contrastPres = v; };
    cls.ownSetters["setContrastEnhancer:"] = [singleBackingMock](SimDisplayInstance *s, float v) {
        s->staged.contrastEnh = v;
        if (singleBackingMock) s->committed.contrastEnh = v;
    };
    if (withReadableGetters) {
        cls.ownGetters["SDRBrightness"] = [](const SimDisplayInstance *s) { return s->committed.sdr; };
        cls.ownGetters["brightnessLimit"] = [](const SimDisplayInstance *s) { return s->committed.limit; };
        cls.ownGetters["indicatorBrightness"] = [](const SimDisplayInstance *s) { return s->committed.indBrt; };
        cls.ownGetters["ambient"] = [](const SimDisplayInstance *s) { return s->committed.ambLux; };
        cls.ownGetters["contrastEnhancer"] = [](const SimDisplayInstance *s) { return s->committed.contrastEnh; };
    }
    cls.ownCommitWithBlock = [singleBackingMock](SimDisplayInstance *s, int *err, CompletionBlock blk) {
        if (err) *err = 0;
        if (singleBackingMock) {
            ++s->baseCommitCalls;
            if (blk) blk();
            return true;
        }
        s->applyDeltaCommitToSwapPacket(&s->baseCommitCalls, std::move(blk));
        return true;
    };
    cls.ownForceCommitWithBlock = [singleBackingMock](SimDisplayInstance *s, int *err, CompletionBlock blk) {
        if (err) *err = 0;
        if (singleBackingMock) {
            ++s->baseCommitCalls;
            if (blk) blk();
            return true;
        }
        s->applyDeltaCommitToSwapPacket(&s->baseCommitCalls, std::move(blk));
        return true;
    };
    cls.ownUpdate = [](SimDisplayInstance *) {};
}

static void reset_global_state() {
    std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
    nm_v2_latched_displays().clear();
    nm_v2_committed_brt().clear();
    for (uint32_t i = 0u; i < gSimSwizzledClassCount; ++i) {
        gSimSwizzledClasses[i] = SimSwizzledClassSlot{};
    }
    gSimSwizzledClassCount = 0u;
    gSimRuntimeClassList.clear();
    gSimRunningDisplays.clear();
    gSimBaseDisplayClass = nullptr;
    gNmV2WsLastGoodNits.store(0.0, std::memory_order_relaxed);
    gMockIoregMilliNits.store(138015, std::memory_order_relaxed);
    gNmV2WsAnyDisplayLatched.store(false, std::memory_order_relaxed);
    gNmV2WsNextCmdBufHealTick.store(0ULL, std::memory_order_relaxed);
    gFakeClockUs.store(1000000ULL, std::memory_order_relaxed);
}

} // namespace

int main() {
    // =========================================================================
    // Suite 1A/1B/1C: 500 Consecutive 120 Hz Direct-C++ White-Point Commits
    //   (bypassing ObjC commitBrightness*, consuming staged -> committed,
    //    resetting staged = NaN, checking (float)staged != (float)committed
    //    across all 8 logged swap fields: 0 NaNs!)
    // =========================================================================
    for (int hookPattern = 1; hookPattern <= 3; ++hookPattern) {
        reset_global_state();
        SimObjcClass baseCls;
        populate_base_ca_display_class(baseCls, /*withReadableGetters=*/false);
        SimObjcClass iomfbSubCls;
        iomfbSubCls.name = "CAWindowServerIOMFBDisplay";
        iomfbSubCls.superCls = &baseCls;
        iomfbSubCls.ownCommitWithBlock = [](SimDisplayInstance *s, int *err, CompletionBlock blk) {
            if (err) *err = 0;
            s->applyDeltaCommitToSwapPacket(&s->subCommitCalls, std::move(blk));
            return true;
        };
        iomfbSubCls.ownForceCommitWithBlock = [](SimDisplayInstance *s, int *err, CompletionBlock blk) {
            if (err) *err = 0;
            s->applyDeltaCommitToSwapPacket(&s->subCommitCalls, std::move(blk));
            return true;
        };
        iomfbSubCls.ownUpdate = [](SimDisplayInstance *) {};

        gSimBaseDisplayClass = &baseCls;
        gSimRuntimeClassList = {&baseCls, &iomfbSubCls};
        swizzle_all_loaded_subclasses(&baseCls);
        clobber_stack_after_init();

        SimDisplayInstance disp;
        disp.isa = &iomfbSubCls;
        gSimRunningDisplays = {&disp};

        // Boot Frame 0 latch
        {
            NmV2ScopedExternalUpdateDepth _extScope;
            clamp_one_display(&disp, &baseCls, true);
        }
        disp.simulateIomfbSwap();
        assert(disp.subCommitCalls == 1u);
        assert(disp.swapBrightnessNanLines == 0u && disp.swapAny8FieldNanLines == 0u);

        // 500 consecutive 120 Hz (8333 us) direct-C++ white-point ramp commits (0 ObjC commitBrightness* calls!)
        for (int frame = 1; frame <= 500; ++frame) {
            if (hookPattern == 1) {
                // 1A: 1 clamp per frame (2 ms-throttled NMV2CommandBuffer commit every 8.333 ms)
                advance_us(8333ULL);
                assert(simulate_ws_cmdbuf_commit_hook());
            } else if (hookPattern == 2) {
                // 1B: beginExternalUpdate: at +0 ms, 1st CB at +1.0 ms (runs, arms 2 ms window),
                //     sub-2ms blur CB at +1.5 ms (throttled!), and final compositing CB at +3.0 ms (>= 2 ms -> runs!)
                advance_us(5333ULL);
                {
                    NmV2ScopedExternalUpdateDepth _extScope;
                    clamp_one_display(&disp, &baseCls, true);
                }
                advance_us(1000ULL);
                assert(simulate_ws_cmdbuf_commit_hook());
                advance_us(500ULL);
                assert(!simulate_ws_cmdbuf_commit_hook());
                advance_us(1500ULL);
                assert(simulate_ws_cmdbuf_commit_hook());
            } else {
                // 1C: 3 clamps per frame: beginExternalUpdate: + -update + NMV2CommandBuffer commit
                advance_us(5333ULL);
                {
                    NmV2ScopedExternalUpdateDepth _extScope;
                    clamp_one_display(&disp, &baseCls, true);
                }
                lookup_update(disp.isa)(&disp);
                advance_us(3000ULL);
                assert(simulate_ws_cmdbuf_commit_hook());
            }
            disp.simulateDirectCppWhitePointCommit(0.3127f + 0.00005f * static_cast<float>(frame));
            disp.simulateIomfbSwap();
        }
        assert(disp.directCppWhitePointCommits == 500u);
        assert(disp.swapCount == 501u);
        assert(disp.swapBrightnessNanLines == 0u);
        assert(disp.swapAny8FieldNanLines == 0u);
        assert(std::fabs(disp.committed.sdr - 138.015f) < 5e-4f);
        assert(std::fabs(disp.committed.limit - 500.0f) < 1e-3f);
        assert(std::fabs(disp.committed.indBrt - 0.0f) < 1e-6f);
        assert(std::fabs(disp.committed.ambLux - 100.0f) < 5e-4f);
        assert(std::fabs(disp.committed.filtAmb - 100.0f) < 5e-4f);
        assert(std::fabs(disp.committed.contrastEnh - 0.0f) < 1e-6f);
    }

    // =========================================================================
    // Suite 1D: Readable-Getter Display Across 500 Consecutive 120 Hz Direct-C++
    //           White-Point Commits (0 NaNs, 0 Spurious Self-Heal Commits, 0 Drift!)
    // =========================================================================
    {
        reset_global_state();
        SimObjcClass rdCls;
        populate_base_ca_display_class(rdCls, /*withReadableGetters=*/true);
        gSimBaseDisplayClass = &rdCls;
        gSimRuntimeClassList = {&rdCls};
        swizzle_all_loaded_subclasses(&rdCls);
        clobber_stack_after_init();

        SimDisplayInstance rdDisp;
        rdDisp.isa = &rdCls;
        gSimRunningDisplays = {&rdDisp};
        {
            NmV2ScopedExternalUpdateDepth _extScope;
            clamp_one_display(&rdDisp, &rdCls, true);
        }
        rdDisp.simulateIomfbSwap();
        assert(rdDisp.baseCommitCalls == 1u && rdDisp.swapAny8FieldNanLines == 0u);

        for (int frame = 1; frame <= 500; ++frame) {
            advance_us(8333ULL);
            assert(simulate_ws_cmdbuf_commit_hook());
            rdDisp.simulateDirectCppWhitePointCommit(0.3127f + 0.00004f * static_cast<float>(frame));
            rdDisp.simulateIomfbSwap();
        }
        assert(rdDisp.directCppWhitePointCommits == 500u);
        assert(rdDisp.baseCommitCalls == 1u); // ZERO spurious ObjC self-heal commits during 500 C++ frames!
        assert(rdDisp.swapBrightnessNanLines == 0u && rdDisp.swapAny8FieldNanLines == 0u);
        assert(std::fabs(rdDisp.committed.sdr - 138.015f) < 5e-4f);
    }

    // =========================================================================
    // Suite 2: 500 Consecutive ObjC commitBrightness* Commits + 500 Interleaved
    //          Direct-C++ White-Point & ObjC Commits (ALS 169 lux + Slider)
    // =========================================================================
    {
        reset_global_state();
        SimObjcClass baseCls;
        populate_base_ca_display_class(baseCls, /*withReadableGetters=*/false);
        gSimBaseDisplayClass = &baseCls;
        gSimRuntimeClassList = {&baseCls};
        swizzle_all_loaded_subclasses(&baseCls);
        clobber_stack_after_init();

        SimDisplayInstance disp;
        disp.isa = &baseCls;
        gSimRunningDisplays = {&disp};
        clamp_one_display(&disp, &baseCls, true);
        disp.simulateIomfbSwap();
        assert(disp.swapAny8FieldNanLines == 0u);

        int err = 0;
        // Live Boot-67 ALS update to 169 lux!
        objc_call_setter(&disp, "setAmbient:", 169.0);
        assert(lookup_commit2(disp.isa, false)(&disp, &err, nullptr) && err == 0);
        disp.simulateIomfbSwap();
        assert(disp.swapAny8FieldNanLines == 0u && std::fabs(disp.committed.ambLux - 169.0f) < 1e-2f);

        // 500 consecutive ObjC commitBrightness* commits (alternating regular & forceCommitBrightness:withBlock:)
        for (int i = 1; i <= 500; ++i) {
            advance_us(8333ULL);
            disp.staged.whitePoint0 = 0.3000f + 0.00005f * static_cast<float>(i);
            const bool force = ((i % 7) == 0);
            assert(lookup_commit2(disp.isa, force)(&disp, &err, nullptr) && err == 0);
            disp.simulateIomfbSwap();
        }
        assert(disp.swapBrightnessNanLines == 0u && disp.swapAny8FieldNanLines == 0u);
        assert(std::fabs(disp.committed.sdr - 138.015f) < 5e-4f);
        assert(std::fabs(disp.committed.ambLux - 169.0f) < 5e-4f);

        // 500 interleaved C++ white-point commits & ObjC commitBrightness* commits (incl. 0-clamp immediate C++ after ObjC!)
        for (int i = 1; i <= 500; ++i) {
            advance_us(4166ULL);
            if ((i % 5) != 0) {
                NmV2ScopedExternalUpdateDepth _extScope;
                clamp_one_display(&disp, &baseCls, true);
            }
            advance_us(4167ULL);
            if ((i % 5) != 0) {
                assert(simulate_ws_cmdbuf_commit_hook());
            }
            if ((i & 1) == 1) {
                disp.simulateDirectCppWhitePointCommit(0.3200f + 0.00003f * static_cast<float>(i));
            } else {
                if (i == 250) objc_call_setter(&disp, "setSDRBrightness:", 57.84);
                assert(lookup_commit2(disp.isa, false)(&disp, &err, nullptr) && err == 0);
            }
            disp.simulateIomfbSwap();
        }
        assert(disp.swapBrightnessNanLines == 0u && disp.swapAny8FieldNanLines == 0u);
        assert(std::fabs(disp.committed.sdr - 57.84f) < 5e-4f);
        assert(std::fabs(disp.committed.ambLux - 169.0f) < 5e-4f);
    }

    // =========================================================================
    // Suite 3: Direct-C++ Partial _XCommitBrightness Wipe Self-Healing
    // =========================================================================
    {
        reset_global_state();
        SimObjcClass cppCls;
        populate_base_ca_display_class(cppCls, /*withReadableGetters=*/true);
        gSimBaseDisplayClass = &cppCls;
        gSimRuntimeClassList = {&cppCls};
        swizzle_all_loaded_subclasses(&cppCls);
        clobber_stack_after_init();

        SimDisplayInstance cppDisp;
        cppDisp.isa = &cppCls;
        gSimRunningDisplays = {&cppDisp};
        clamp_one_display(&cppDisp, &cppCls, true);
        cppDisp.simulateIomfbSwap();
        assert(cppDisp.swapAny8FieldNanLines == 0u);

        cppDisp.simulateDirectCppPartialWipe(/*newLimit=*/414.828f, /*newAmbient=*/37.0f);
        assert(std::isnan(cppDisp.committed.sdr));
        advance_us(8333ULL);
        assert(simulate_ws_cmdbuf_commit_hook());
        cppDisp.simulateIomfbSwap();
        assert(cppDisp.swapBrightnessNanLines == 0u && cppDisp.swapAny8FieldNanLines == 0u);
        assert(std::fabs(cppDisp.committed.sdr - 138.015f) < 1e-2f);
        assert(std::fabs(cppDisp.committed.limit - 414.828f) < 1e-2f);
        assert(std::fabs(cppDisp.committed.ambLux - 37.0f) < 1e-2f);
    }

    // =========================================================================
    // Suite 4: ci_build_v65.py run_ws_display_brightness_host_test Gate
    // =========================================================================
    {
        reset_global_state();
        gMockIoregMilliNits.store(245000, std::memory_order_relaxed);
        SimObjcClass ciMockCls;
        populate_base_ca_display_class(ciMockCls, /*withReadableGetters=*/true, /*singleBackingMock=*/true);
        gSimBaseDisplayClass = &ciMockCls;
        gSimRuntimeClassList = {&ciMockCls};
        swizzle_all_loaded_subclasses(&ciMockCls);
        clobber_stack_after_init();

        SimDisplayInstance d1;
        d1.isa = &ciMockCls;
        d1.committed.ambLux = 0.0f; // Real hardware starts with finite 0.0 -> setAmbient: MUST be skipped pre-latch!
        gSimRunningDisplays = {&d1};
        clamp_one_display(&d1, &ciMockCls, false);
        assert(d1.baseCommitCalls == 0u && d1.ambSetterCalls == 0u);

        // Simulate beginExternalUpdate: on d1 (clamp_one_display(d1) + clamp_running_displays skipping selfObj d1)
        {
            NmV2ScopedExternalUpdateDepth _extScope;
            clamp_one_display(&d1, &ciMockCls, true);
            for (SimDisplayInstance *rd : gSimRunningDisplays) {
                if (rd && rd != &d1) clamp_one_display(rd, &ciMockCls, true);
            }
        }
        assert(d1.baseCommitCalls == 1u && d1.ambSetterCalls == 0u);
        assert(std::fabs(d1.committed.sdr - 245.0f) < 1e-2f);

        // 10 idle 120 Hz beginExternalUpdate: frames -> 0 duplicate commits!
        for (int f = 0; f < 10; ++f) {
            NmV2ScopedExternalUpdateDepth _extScope;
            clamp_one_display(&d1, &ciMockCls, true);
        }
        assert(d1.baseCommitCalls == 1u);

        // setAmbient:NAN when amb started at 0.0 without ever calling external setAmbient: MUST resolve to 100.0!
        objc_call_setter(&d1, "setAmbient:", NAN);
        assert(std::fabs(d1.committed.ambLux - 100.0f) < 1e-2f);

        int err = 0;
        for (double targetNits : {57.84, 3.196, 0.0}) {
            objc_call_setter(&d1, "setSDRBrightness:", targetNits);
            assert(lookup_commit2(d1.isa, false)(&d1, &err, nullptr) && err == 0);
            const uint32_t commitsAfter = d1.baseCommitCalls;
            for (int f = 0; f < 10; ++f) {
                NmV2ScopedExternalUpdateDepth _extScope;
                clamp_one_display(&d1, &ciMockCls, true);
            }
            assert(d1.baseCommitCalls == commitsAfter);
            assert(std::fabs(static_cast<double>(d1.committed.sdr) - targetNits) < 1e-4);
        }
    }

    std::puts("PASS NM66-3: 500x3 Direct-C++ 120Hz White-Point Commits + 500 ObjC + 500 Interleaved + Gate45 (0 NaNs!)");
    return 0;
}
