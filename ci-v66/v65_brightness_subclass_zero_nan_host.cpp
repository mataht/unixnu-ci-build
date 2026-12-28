// SPDX-License-Identifier: BSD-2-Clause-Patent
// V65 Concrete-Subclass, C++-Commit Self-Healing & Delta-Swap 0-NaN Host Verification Suite.
// Compiled under Clang++ -std=c++20 -Wall -Wextra -Werror AND GCC -fsanitize=address,undefined
// (run with ASAN_OPTIONS=detect_leaks=0:detect_stack_use_after_return=1) + .o symbol gate (0 _GLOBAL__sub_I_*).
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

static constexpr float kNmV2MinPosNormalFloat = 1.17549435e-38f;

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

enum NmV2CommitSelectorKind : uint32_t {
    kNmV2CommitSel1         = 0u,
    kNmV2CommitSel0         = 1u,
    kNmV2CommitSelWithBlk   = 2u,
    kNmV2ForceCommitWithBlk = 3u,
    kNmV2ForceCommitSel1    = 4u,
    kNmV2ForceCommitSel0    = 5u,
};

struct NmV2CommittedBrightnessState {
    bool committed = false;
    bool hasSdr = false, hasBrt = false, hasFilt = false, hasDig = false, hasLim = false, hasAmb = false, hasCe = false;
    double sdr = 0.0, brt = 0.0, filt = 0.0, dig = 0.0, lim = 0.0, amb = 0.0, ce = 0.0;
    uint32_t stagedMask = 0u;
    uint32_t everSetMask = 0u;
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
    float prevLimF = -1.0f;
    float prevIndF = -1.0f;
    float prevAmbF = -1.0f;
    float prevFiltAmbF = -1.0f;
    float prevLowAmbF = -1.0f;
    float prevHighAmbF = -1.0f;
    float prevContrastPresF = -1.0f;
    float prevContrastEnhF = -1.0f;
    uint64_t firstSeenTick = 0ULL;
    uint64_t lastCommitTick = 0ULL;
};

static std::atomic<uint64_t> gFakeClockUs{1000000ULL};
static uint64_t now_us() noexcept { return gFakeClockUs.load(std::memory_order_relaxed); }
static void advance_us(uint64_t deltaUs) noexcept { gFakeClockUs.fetch_add(deltaUs, std::memory_order_relaxed); }

static std::atomic<double> gNmV2WsLastGoodNits{0.0};
static std::atomic<int64_t> gMockIoregMilliNits{138015}; // 138.015 nits (~0.3621 DisplayServices slider)
static std::atomic<bool> gNmV2WsAnyDisplayLatched{false};
static thread_local uint32_t sNmV2InBeginExternalUpdate = 0u;
static thread_local uint32_t sNmV2InInternalRestage = 0u;
static thread_local uint32_t sNmV2InSwizzledCommit = 0u;
static thread_local uint32_t sNmV2InDisplayUpdateHook = 0u;

struct NmV2ScopedExternalUpdateDepth {
    NmV2ScopedExternalUpdateDepth() noexcept { ++sNmV2InBeginExternalUpdate; }
    ~NmV2ScopedExternalUpdateDepth() noexcept { if (sNmV2InBeginExternalUpdate > 0u) --sNmV2InBeginExternalUpdate; }
};
struct NmV2ScopedInternalRestage {
    NmV2ScopedInternalRestage() noexcept { ++sNmV2InInternalRestage; }
    ~NmV2ScopedInternalRestage() noexcept { if (sNmV2InInternalRestage > 0u) --sNmV2InInternalRestage; }
};
struct NmV2ScopedSwizzledCommitDepth {
    NmV2ScopedSwizzledCommitDepth() noexcept { ++sNmV2InSwizzledCommit; }
    ~NmV2ScopedSwizzledCommitDepth() noexcept { if (sNmV2InSwizzledCommit > 0u) --sNmV2InSwizzledCommit; }
};
struct NmV2ScopedDisplayUpdateDepth {
    NmV2ScopedDisplayUpdateDepth() noexcept { ++sNmV2InDisplayUpdateHook; }
    ~NmV2ScopedDisplayUpdateDepth() noexcept { if (sNmV2InDisplayUpdateHook > 0u) --sNmV2InDisplayUpdateHook; }
};
static thread_local uint32_t sNmV2InSelfHealCommit = 0u;
struct NmV2ScopedSelfHealCommit {
    NmV2ScopedSelfHealCommit() noexcept { ++sNmV2InSelfHealCommit; }
    ~NmV2ScopedSelfHealCommit() noexcept { if (sNmV2InSelfHealCommit > 0u) --sNmV2InSelfHealCommit; }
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

static double nm_v2_resolve_fallback_nits() noexcept {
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
        std::strcmp(selName, "setAmbientBrightness:") == 0) return kNmV2BrtBitAmb;
    if (std::strcmp(selName, "setFilteredAmbient:") == 0) return kNmV2BrtBitFiltAmb;
    if (std::strcmp(selName, "setLowAmbientStrength:") == 0) return kNmV2BrtBitLowAmbStr;
    if (std::strcmp(selName, "setHighAmbientStrength:") == 0) return kNmV2BrtBitHighAmbStr;
    if (std::strcmp(selName, "setContrastPreservation:") == 0) return kNmV2BrtBitContrastPres;
    if (std::strcmp(selName, "setContrastEnhancer:") == 0) return kNmV2BrtBitContrastEnh;
    return 0u;
}

// Simulated Objective-C class hierarchy (NSObject -> CAWindowServerDisplay -> CAWindowServerIOMFBDisplay)
struct SimDisplayInstance;
using CompletionBlock = std::function<void()>;
using SetterImp = std::function<void(SimDisplayInstance *, float)>;
using GetterImp = std::function<float(const SimDisplayInstance *)>;
using Commit2Imp = std::function<bool(SimDisplayInstance *, int *, CompletionBlock)>;
using Commit1Imp = std::function<bool(SimDisplayInstance *, int *)>;
using UpdateImp = std::function<void(SimDisplayInstance *)>;

struct SimObjcClass {
    const char *name = "";
    SimObjcClass *superCls = nullptr;
    std::unordered_map<std::string, SetterImp> ownSetters;
    std::unordered_map<std::string, GetterImp> ownGetters;
    Commit2Imp ownCommitWithBlock;
    Commit2Imp ownForceCommitWithBlock;
    Commit1Imp ownCommit1;
    UpdateImp ownUpdate;
};

static bool sim_class_inherits_from(SimObjcClass *cls, SimObjcClass *base) noexcept {
    for (SimObjcClass *c = cls; c != nullptr; c = c->superCls) {
        if (c == base) return true;
    }
    return false;
}

static constexpr uint32_t kMaxSimSwizzledClasses = 32u;
struct SimSwizzledClassSlot {
    SimObjcClass *cls = nullptr;
    std::unordered_map<std::string, GetterImp> rawGetters;
};
static SimSwizzledClassSlot gSimSwizzledClasses[kMaxSimSwizzledClasses];
static uint32_t gSimSwizzledClassCount = 0u;
static std::vector<SimObjcClass *> gSimRuntimeClassList;

// Exact hardware model of QuartzCore CA::WindowServer::IOMFBDisplay:
// 1. Holds C++ `staged` and `committed` structs, plus `pendingSwap` delta packet!
// 2. When `deltaSwapMode == true` (exact macOS 27.3 behavior proven from L1264/L1665/L1669!),
//    commit_brightness() populates `pendingSwap.<field> = (staged.<field> != committed.<field>) ? staged.<field> : NAN`!
//    If ANY field (including whitePoint!) changed while staged.sdr == committed.sdr, pendingSwapDirty
//    is true with pendingSwap.swapBrt == NAN, which logs "Display 1 swap brightness: nan, ..." on swap!
// 3. Also supports direct C++ `_XCommitBrightness` partial commits that bypass ALL Objective-C methods
//    and wipe unstaged fields to NaN!
struct IomfbFloatPacket {
    float swapBrt = NAN;
    float sdr = NAN;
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

    bool anyLoggedScalarNan() const noexcept {
        return !std::isfinite(swapBrt) || !std::isfinite(limit) ||
               !std::isfinite(indBrt) || !std::isfinite(ambLux) ||
               !std::isfinite(lowAmbStr) || !std::isfinite(highAmbStr) ||
               !std::isfinite(contrastPres) || !std::isfinite(contrastEnh);
    }
};

struct SimDisplayInstance {
    SimObjcClass *isa = nullptr;
    IomfbFloatPacket staged{};
    IomfbFloatPacket committed{};
    IomfbFloatPacket pendingSwap{};
    bool hasEverCommitted = false;
    bool pendingSwapDirty = false;
    bool deltaSwapMode = true;

    uint32_t swapCount = 0u;
    uint32_t swapBrightnessNanLines = 0u;
    uint32_t swapAnyScalarNanLines = 0u;
    uint32_t baseCommitCalls = 0u;
    uint32_t subCommitCalls = 0u;
    uint32_t setterWrapperDepthMax = 0u;
    uint32_t ambSetterCalls = 0u;

    void applyCppCommit(uint32_t *counter, CompletionBlock blk) {
        if (counter) (*counter)++;
        // CAWindowServerDisplay rejects negative contrastEnhancer < 0.0f by leaving it NaN!
        if (staged.contrastEnh < 0.0f) {
            staged.contrastEnh = NAN;
        }
        auto mergeStaged = [](float stagedV, float prevV) -> float {
            return std::isfinite(stagedV) ? stagedV : prevV;
        };
        IomfbFloatPacket nextCommitted = committed;
        nextCommitted.sdr = mergeStaged(staged.sdr, committed.sdr);
        nextCommitted.swapBrt = mergeStaged(staged.swapBrt, nextCommitted.sdr);
        nextCommitted.filtBrt = mergeStaged(staged.filtBrt, nextCommitted.sdr);
        nextCommitted.digBrt = mergeStaged(staged.digBrt, nextCommitted.sdr);
        nextCommitted.maxBrt = mergeStaged(staged.maxBrt, committed.maxBrt);
        nextCommitted.limit = mergeStaged(staged.limit, committed.limit);
        nextCommitted.indBrt = mergeStaged(staged.indBrt, committed.indBrt);
        nextCommitted.indLim = mergeStaged(staged.indLim, committed.indLim);
        nextCommitted.ambLux = mergeStaged(staged.ambLux, committed.ambLux);
        nextCommitted.filtAmb = mergeStaged(staged.filtAmb, committed.filtAmb);
        nextCommitted.potHeadroom = mergeStaged(staged.potHeadroom, committed.potHeadroom);
        nextCommitted.headroom = mergeStaged(staged.headroom, committed.headroom);
        nextCommitted.lowAmbStr = mergeStaged(staged.lowAmbStr, committed.lowAmbStr);
        nextCommitted.highAmbStr = mergeStaged(staged.highAmbStr, committed.highAmbStr);
        nextCommitted.contrastPres = mergeStaged(staged.contrastPres, committed.contrastPres);
        nextCommitted.contrastEnh = mergeStaged(staged.contrastEnh, committed.contrastEnh);
        nextCommitted.whitePoint0 = staged.whitePoint0;

        auto deltaOrVal = [&](float nextV, float prevV) -> float {
            if (!deltaSwapMode || !hasEverCommitted) return nextV;
            if (!std::isfinite(nextV)) return NAN;
            if (!std::isfinite(prevV)) return nextV;
            return (nextV != prevV) ? nextV : NAN;
        };
        pendingSwap.swapBrt = deltaOrVal(nextCommitted.sdr, committed.sdr);
        pendingSwap.sdr = pendingSwap.swapBrt;
        pendingSwap.limit = deltaOrVal(nextCommitted.limit, committed.limit);
        pendingSwap.indBrt = deltaOrVal(nextCommitted.indBrt, committed.indBrt);
        pendingSwap.ambLux = deltaOrVal(nextCommitted.ambLux, committed.ambLux);
        pendingSwap.lowAmbStr = deltaOrVal(nextCommitted.lowAmbStr, committed.lowAmbStr);
        pendingSwap.highAmbStr = deltaOrVal(nextCommitted.highAmbStr, committed.highAmbStr);
        pendingSwap.contrastPres = deltaOrVal(nextCommitted.contrastPres, committed.contrastPres);
        pendingSwap.contrastEnh = deltaOrVal(nextCommitted.contrastEnh, committed.contrastEnh);

        const bool wpChanged = !hasEverCommitted || (nextCommitted.whitePoint0 != committed.whitePoint0);
        const bool anyScalarChanged = !hasEverCommitted ||
            std::isfinite(pendingSwap.swapBrt) || std::isfinite(pendingSwap.limit) ||
            std::isfinite(pendingSwap.indBrt) || std::isfinite(pendingSwap.ambLux) ||
            std::isfinite(pendingSwap.lowAmbStr) || std::isfinite(pendingSwap.highAmbStr) ||
            std::isfinite(pendingSwap.contrastPres) || std::isfinite(pendingSwap.contrastEnh);

        committed = nextCommitted;
        hasEverCommitted = true;
        pendingSwapDirty = wpChanged || anyScalarChanged;
        if (std::isfinite(committed.sdr) && committed.sdr > 0.0f) {
            gMockIoregMilliNits.store(static_cast<int64_t>(committed.sdr * 1000.0f), std::memory_order_relaxed);
        }

        // Reset write-only per-transaction staging struct back to NaN after commit!
        const float keepWp = staged.whitePoint0;
        staged = IomfbFloatPacket{};
        staged.whitePoint0 = keepWp;
        if (blk) blk();
    }

    // Simulates direct CARenderServer C++ _XCommitBrightness bypassing ObjC completely
    // and wiping unstaged fields to NaN!
    void simulateDirectCppPartialCommit(float newLimit, float newAmbient) {
        IomfbFloatPacket partial{};
        partial.limit = newLimit;
        partial.ambLux = newAmbient;
        partial.filtAmb = newAmbient;
        committed = partial;
        pendingSwap = partial;
        pendingSwapDirty = true;
        staged = IomfbFloatPacket{};
        if (std::isfinite(newLimit)) staged.limit = newLimit;
        if (std::isfinite(newAmbient)) staged.ambLux = newAmbient;
    }

    void simulateIomfbSwap() {
        swapCount++;
        if (!hasEverCommitted || !std::isfinite(committed.sdr)) {
            swapBrightnessNanLines++;
            swapAnyScalarNanLines++;
            return;
        }
        if (pendingSwapDirty) {
            if (!std::isfinite(pendingSwap.swapBrt)) {
                swapBrightnessNanLines++;
            }
            if (pendingSwap.anyLoggedScalarNan()) {
                swapAnyScalarNanLines++;
            }
            pendingSwapDirty = false;
        }
    }
};

static SetterImp lookup_setter(SimObjcClass *cls, const char *sel) {
    for (SimObjcClass *c = cls; c != nullptr; c = c->superCls) {
        auto it = c->ownSetters.find(sel);
        if (it != c->ownSetters.end()) return it->second;
    }
    return nullptr;
}
static GetterImp lookup_getter(SimObjcClass *cls, const char *sel) {
    for (SimObjcClass *c = cls; c != nullptr; c = c->superCls) {
        auto it = c->ownGetters.find(sel);
        if (it != c->ownGetters.end()) return it->second;
    }
    return nullptr;
}
static Commit2Imp lookup_commit2(SimObjcClass *cls, bool force) {
    for (SimObjcClass *c = cls; c != nullptr; c = c->superCls) {
        Commit2Imp fn = force ? c->ownForceCommitWithBlock : c->ownCommitWithBlock;
        if (fn) return fn;
    }
    return nullptr;
}
[[maybe_unused]] static Commit1Imp lookup_commit1(SimObjcClass *cls) {
    for (SimObjcClass *c = cls; c != nullptr; c = c->superCls) {
        if (c->ownCommit1) return c->ownCommit1;
    }
    return nullptr;
}
static UpdateImp lookup_update(SimObjcClass *cls) {
    for (SimObjcClass *c = cls; c != nullptr; c = c->superCls) {
        if (c->ownUpdate) return c->ownUpdate;
    }
    return nullptr;
}

static void objc_call_setter(SimDisplayInstance *d, const char *sel, double v) {
    if (auto fn = lookup_setter(d->isa, sel)) fn(d, static_cast<float>(v));
}
static bool read_raw_getter(const SimDisplayInstance *d, const char *sel, double *outVal) {
    for (SimObjcClass *c = d->isa; c != nullptr; c = c->superCls) {
        for (uint32_t i = 0u; i < gSimSwizzledClassCount; ++i) {
            if (gSimSwizzledClasses[i].cls == c) {
                auto it = gSimSwizzledClasses[i].rawGetters.find(sel);
                if (it != gSimSwizzledClasses[i].rawGetters.end()) {
                    *outVal = static_cast<double>(it->second(d));
                    return true;
                }
            }
        }
    }
    if (auto fn = lookup_getter(d->isa, sel)) {
        *outVal = static_cast<double>(fn(d));
        return true;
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

static void ensure_class_swizzled(SimObjcClass *targetCls, SimObjcClass *baseCls);
static void clamp_one_display(SimDisplayInstance *d, SimObjcClass *baseCls, bool allowCommit);

static bool commit_display_brightness(SimDisplayInstance *d) {
    int err = 0;
    for (SimObjcClass *c = d->isa; c != nullptr; c = c->superCls) {
        if (c->ownForceCommitWithBlock) {
            if (c->ownForceCommitWithBlock(d, &err, nullptr)) return true;
        }
        if (c->ownCommitWithBlock) {
            if (c->ownCommitWithBlock(d, &err, nullptr)) return true;
        }
        if (c->ownCommit1) {
            return c->ownCommit1(d, &err);
        }
    }
    return false;
}

static bool swizzled_commit_ex(SimDisplayInstance *d,
                               SimObjcClass *baseCls,
                               bool isForce,
                               std::function<bool(int *, CompletionBlock)> directOrig,
                               int *errOut,
                               CompletionBlock commitBlock) {
    if (!d) return true;
    ensure_class_swizzled(d->isa, baseCls);
    if (sNmV2InSwizzledCommit > 0u) {
        int innerErr = 0;
        const bool ok = directOrig(&innerErr, std::move(commitBlock));
        if (errOut) *errOut = ok ? 0 : innerErr;
        return ok;
    }

    const uintptr_t key = reinterpret_cast<uintptr_t>(d);
    bool alreadyBootInit = false;
    NmV2CommittedBrightnessState snap{};
    {
        std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
        alreadyBootInit = (nm_v2_latched_displays().count(key) != 0u);
        const auto it = nm_v2_committed_brt().find(key);
        if (it != nm_v2_committed_brt().end()) snap = it->second;
    }
    if (!alreadyBootInit) {
        clamp_one_display(d, baseCls, false);
    }

    double curSdr = 0.0, curLim = 0.0, curInd = 0.0, curAmb = 0.0, curFiltAmb = 0.0, curCe = 0.0;
    const bool hasSdr = read_raw_getter(d, "SDRBrightness", &curSdr);
    const bool hasLim = read_raw_getter(d, "brightnessLimit", &curLim);
    const bool hasInd = read_raw_getter(d, "indicatorBrightness", &curInd);
    const bool hasAmb = read_raw_getter(d, "ambient", &curAmb);
    const bool hasFiltAmb = read_raw_getter(d, "filteredAmbient", &curFiltAmb);
    const bool hasCe = read_raw_getter(d, "contrastEnhancer", &curCe);

    const double fallbackNits = nm_v2_resolve_fallback_nits();
    const double baseSdr = ((snap.everSetMask & kNmV2BrtBitSdr) != 0u && std::isfinite(snap.lastSdr) && snap.lastSdr >= 0.0)
        ? snap.lastSdr : fallbackNits;
    const double effSdr = ((snap.stagedMask & kNmV2BrtBitSdr) != 0u)
        ? snap.lastSdr
        : (hasSdr ? ((!std::isfinite(curSdr) || curSdr < 0.0) ? baseSdr : curSdr) : baseSdr);
    const double saneLim = (std::isfinite(snap.lastLim) && snap.lastLim > 0.0) ? snap.lastLim : 500.0;
    const double effLim = ((snap.stagedMask & kNmV2BrtBitBrtLim) != 0u)
        ? snap.lastLim
        : (hasLim ? ((!std::isfinite(curLim) || curLim <= 0.0) ? saneLim : curLim) : saneLim);
    const double saneInd = (std::isfinite(snap.lastInd) && snap.lastInd >= 0.0) ? snap.lastInd : 0.0;
    const double effInd = ((snap.stagedMask & kNmV2BrtBitIndBrt) != 0u)
        ? snap.lastInd
        : ((hasInd && std::isfinite(curInd) && curInd >= 0.0) ? curInd : saneInd);
    const double saneAmb = ((snap.everSetMask & kNmV2BrtBitAmb) != 0u && std::isfinite(snap.lastAmb) && snap.lastAmb >= 0.0)
        ? snap.lastAmb : 100.0;
    const double effAmb = ((snap.stagedMask & kNmV2BrtBitAmb) != 0u)
        ? snap.lastAmb
        : ((hasAmb && std::isfinite(curAmb) && curAmb >= 0.0) ? curAmb : saneAmb);
    const double saneFiltAmb = ((snap.stagedMask & kNmV2BrtBitAmb) != 0u) ? snap.lastAmb : effAmb;
    const double effFiltAmb = ((snap.stagedMask & kNmV2BrtBitFiltAmb) != 0u)
        ? snap.lastFiltAmb
        : ((hasFiltAmb && std::isfinite(curFiltAmb) && curFiltAmb >= 0.0) ? curFiltAmb : saneFiltAmb);
    const double effCe = ((snap.stagedMask & kNmV2BrtBitContrastEnh) != 0u)
        ? snap.lastContrastEnh
        : ((hasCe && std::isfinite(curCe) && curCe >= 0.0) ? curCe : 0.0);

    {
        NmV2ScopedInternalRestage _restageScope;
        if (hasSdr ? (!std::isfinite(curSdr) || curSdr < 0.0) : ((snap.stagedMask & kNmV2BrtBitSdr) == 0u)) {
            objc_call_setter(d, "setSDRBrightness:", effSdr);
        }
        objc_call_setter(d, "setBrightness:", effSdr);
        objc_call_setter(d, "setFilteredBrightness:", effSdr);
        objc_call_setter(d, "setDigitalBrightness:", effSdr);
        if ((snap.stagedMask & kNmV2BrtBitMaxBrt) == 0u) objc_call_setter(d, "setMaximumBrightness:", 500.0);
        if (hasLim ? (!std::isfinite(curLim) || curLim <= 0.0) : ((snap.stagedMask & kNmV2BrtBitBrtLim) == 0u)) {
            objc_call_setter(d, "setBrightnessLimit:", effLim);
        }
        if (hasInd ? (!std::isfinite(curInd) || curInd < 0.0) : ((snap.stagedMask & kNmV2BrtBitIndBrt) == 0u)) {
            objc_call_setter(d, "setIndicatorBrightness:", effInd);
        }
        if ((snap.stagedMask & kNmV2BrtBitIndBrtLim) == 0u) objc_call_setter(d, "setIndicatorBrightnessLimit:", 500.0);
        if (hasAmb ? (!std::isfinite(curAmb) || curAmb < 0.0) : ((snap.stagedMask & kNmV2BrtBitAmb) == 0u)) {
            objc_call_setter(d, "setAmbient:", effAmb);
        }
        if (hasFiltAmb ? (!std::isfinite(curFiltAmb) || curFiltAmb < 0.0) : ((snap.stagedMask & kNmV2BrtBitFiltAmb) == 0u)) {
            objc_call_setter(d, "setFilteredAmbient:", effFiltAmb);
        }
        objc_call_setter(d, "setPotentialHeadroom:", 1.0);
        objc_call_setter(d, "setHeadroom:", 1.0);
        objc_call_setter(d, "setLowAmbientStrength:", 0.0);
        objc_call_setter(d, "setHighAmbientStrength:", 0.0);
        objc_call_setter(d, "setContrastPreservation:", 0.0);
        objc_call_setter(d, "setContrastEnhancer:", effCe);
    }

    const bool rawAnyInvalid =
        (hasSdr && (!std::isfinite(curSdr) || curSdr < 0.0)) ||
        (hasLim && (!std::isfinite(curLim) || curLim <= 0.0)) ||
        (hasInd && (!std::isfinite(curInd) || curInd < 0.0)) ||
        (hasAmb && (!std::isfinite(curAmb) || curAmb < 0.0)) ||
        (hasFiltAmb && (!std::isfinite(curFiltAmb) || curFiltAmb < 0.0)) ||
        (hasCe && (!std::isfinite(curCe) || curCe < 0.0));

    auto sameField = [](bool hasA, double a, bool hasB, double b) -> bool {
        if (hasA != hasB) return false;
        if (!hasA) return true;
        return std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) <= 1e-2;
    };
    if (!isForce && !commitBlock && sNmV2InSelfHealCommit == 0u && !rawAnyInvalid &&
        sNmV2InBeginExternalUpdate > 0u && alreadyBootInit && snap.committed && snap.stagedMask == 0u &&
        sameField(hasSdr, effSdr, snap.hasSdr, snap.sdr) &&
        sameField(hasLim, effLim, snap.hasLim, snap.lim)) {
        if (errOut) *errOut = 0;
        return true;
    }

    const float commitSdrF = nm_v2_ensure_distinct_commit_float(
        effSdr, 0.0, snap.hasPrevCommitFloats, snap.prevSdrF,
        hasSdr && (snap.stagedMask & kNmV2BrtBitSdr) == 0u && snap.hasPrevCommitFloats, curSdr);
    const float commitLimF = nm_v2_ensure_distinct_commit_float(
        effLim, 1.0, snap.hasPrevCommitFloats, snap.prevLimF,
        hasLim && (snap.stagedMask & kNmV2BrtBitBrtLim) == 0u && snap.hasPrevCommitFloats, curLim);
    const float commitIndF = nm_v2_ensure_distinct_commit_float(
        effInd, 0.0, snap.hasPrevCommitFloats, snap.prevIndF,
        hasInd && (snap.stagedMask & kNmV2BrtBitIndBrt) == 0u && snap.hasPrevCommitFloats, curInd);
    const float commitAmbF = nm_v2_ensure_distinct_commit_float(
        effAmb, 0.0, snap.hasPrevCommitFloats, snap.prevAmbF,
        hasAmb && (snap.stagedMask & kNmV2BrtBitAmb) == 0u && snap.hasPrevCommitFloats, curAmb);
    const float commitFiltAmbF = nm_v2_ensure_distinct_commit_float(
        effFiltAmb, 0.0, snap.hasPrevCommitFloats, snap.prevFiltAmbF,
        hasFiltAmb && (snap.stagedMask & kNmV2BrtBitFiltAmb) == 0u && snap.hasPrevCommitFloats, curFiltAmb);
    const float commitLowAmbF = nm_v2_ensure_distinct_commit_float(0.0, 0.0, snap.hasPrevCommitFloats, snap.prevLowAmbF);
    const float commitHighAmbF = nm_v2_ensure_distinct_commit_float(0.0, 0.0, snap.hasPrevCommitFloats, snap.prevHighAmbF);
    const float commitContrastPresF = nm_v2_ensure_distinct_commit_float(0.0, 0.0, snap.hasPrevCommitFloats, snap.prevContrastPresF);
    const float commitCeF = nm_v2_ensure_distinct_commit_float(
        effCe, 0.0, snap.hasPrevCommitFloats, snap.prevContrastEnhF,
        hasCe && (snap.stagedMask & kNmV2BrtBitContrastEnh) == 0u && snap.hasPrevCommitFloats, curCe);
    if (snap.hasPrevCommitFloats) {
        NmV2ScopedInternalRestage _ditherScope;
        objc_call_setter(d, "setSDRBrightness:", commitSdrF);
        objc_call_setter(d, "setBrightness:", commitSdrF);
        objc_call_setter(d, "setFilteredBrightness:", commitSdrF);
        objc_call_setter(d, "setDigitalBrightness:", commitSdrF);
        objc_call_setter(d, "setBrightnessLimit:", commitLimF);
        objc_call_setter(d, "setIndicatorBrightness:", commitIndF);
        objc_call_setter(d, "setAmbient:", commitAmbF);
        objc_call_setter(d, "setFilteredAmbient:", commitFiltAmbF);
        objc_call_setter(d, "setLowAmbientStrength:", commitLowAmbF);
        objc_call_setter(d, "setHighAmbientStrength:", commitHighAmbF);
        objc_call_setter(d, "setContrastPreservation:", commitContrastPresF);
        objc_call_setter(d, "setContrastEnhancer:", commitCeF);
    }

    int localErr = 0;
    bool ok = false;
    {
        NmV2ScopedSwizzledCommitDepth _commitScope;
        ok = directOrig(&localErr, std::move(commitBlock));
    }

    const uint64_t doneUs = now_us();
    {
        std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
        auto &st = nm_v2_committed_brt()[key];
        st.stagedMask = 0u;
        if (ok) {
            if (std::isfinite(effSdr) && effSdr > 0.0) {
                gNmV2WsLastGoodNits.store(effSdr, std::memory_order_relaxed);
            }
            nm_v2_latched_displays().insert(key);
            gNmV2WsAnyDisplayLatched.store(true, std::memory_order_release);
            st.committed = true;
            if (st.firstSeenTick == 0ULL) st.firstSeenTick = doneUs;
            st.lastCommitTick = doneUs;
            st.hasSdr = hasSdr; st.sdr = effSdr;
            st.hasLim = hasLim; st.lim = effLim;
            st.hasAmb = hasAmb; st.amb = effAmb;
            st.hasCe = hasCe; st.ce = effCe;
            st.hasPrevCommitFloats = true;
            st.prevSdrF = commitSdrF;
            st.prevLimF = commitLimF;
            st.prevIndF = commitIndF;
            st.prevAmbF = commitAmbF;
            st.prevFiltAmbF = commitFiltAmbF;
            st.prevLowAmbF = commitLowAmbF;
            st.prevHighAmbF = commitHighAmbF;
            st.prevContrastPresF = commitContrastPresF;
            st.prevContrastEnhF = commitCeF;
        }
    }
    if (errOut) *errOut = ok ? 0 : localErr;
    return ok;
}

static void clamp_one_display(SimDisplayInstance *d, SimObjcClass *baseCls, bool allowCommit) {
    if (!d || sNmV2InSwizzledCommit > 0u) return;
    ensure_class_swizzled(d->isa, baseCls);

    const uint64_t nowUs = now_us();
    const uintptr_t key = reinterpret_cast<uintptr_t>(d);
    bool alreadyLatched = false;
    NmV2CommittedBrightnessState snap{};
    {
        std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
        alreadyLatched = (nm_v2_latched_displays().count(key) != 0u);
        auto &st = nm_v2_committed_brt()[key];
        if (st.firstSeenTick == 0ULL) st.firstSeenTick = nowUs;
        snap = st;
    }

    double curSdr = 0.0, curLim = 0.0, curInd = 0.0, curAmb = 0.0, curCe = 0.0;
    const bool hasSdr = read_raw_getter(d, "SDRBrightness", &curSdr);
    const bool hasLim = read_raw_getter(d, "brightnessLimit", &curLim);
    const bool hasInd = read_raw_getter(d, "indicatorBrightness", &curInd);
    const bool hasAmb = read_raw_getter(d, "ambient", &curAmb);
    const bool hasCe = read_raw_getter(d, "contrastEnhancer", &curCe);

    bool externalCppDirty = false;
    {
        std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
        auto &st = nm_v2_committed_brt()[key];
        if (hasSdr && std::isfinite(curSdr) && curSdr > 0.0 && (snap.stagedMask & kNmV2BrtBitSdr) == 0u) {
            if (snap.committed && snap.hasSdr && std::fabs(curSdr - snap.sdr) > 1e-2) externalCppDirty = true;
            st.lastSdr = curSdr; st.everSetMask |= kNmV2BrtBitSdr;
            snap.lastSdr = curSdr; snap.everSetMask |= kNmV2BrtBitSdr;
        }
        if (hasLim && std::isfinite(curLim) && curLim > 0.0 && (snap.stagedMask & kNmV2BrtBitBrtLim) == 0u) {
            if (snap.committed && snap.hasLim && std::fabs(curLim - snap.lim) > 1e-2) externalCppDirty = true;
            st.lastLim = curLim; st.everSetMask |= kNmV2BrtBitBrtLim;
            snap.lastLim = curLim; snap.everSetMask |= kNmV2BrtBitBrtLim;
        }
        if (hasAmb && std::isfinite(curAmb) && curAmb > 0.0 && (snap.stagedMask & kNmV2BrtBitAmb) == 0u) {
            if (snap.committed && snap.hasAmb && std::fabs(curAmb - snap.amb) > 1e-2) externalCppDirty = true;
            st.lastAmb = curAmb; st.everSetMask |= kNmV2BrtBitAmb;
            snap.lastAmb = curAmb; snap.everSetMask |= kNmV2BrtBitAmb;
        }
    }

    const bool anyRawGetterInvalid =
        (hasSdr && (!std::isfinite(curSdr) || curSdr < 0.0)) ||
        (hasLim && (!std::isfinite(curLim) || curLim <= 0.0)) ||
        (hasInd && (!std::isfinite(curInd) || curInd < 0.0)) ||
        (hasAmb && (!std::isfinite(curAmb) || curAmb < 0.0)) ||
        (hasCe && (!std::isfinite(curCe) || curCe < 0.0));

    double fallbackNits = nm_v2_resolve_fallback_nits();
    if (hasSdr && std::isfinite(curSdr) && curSdr > 0.0) {
        gNmV2WsLastGoodNits.store(curSdr, std::memory_order_relaxed);
        fallbackNits = curSdr;
    } else if ((snap.everSetMask & kNmV2BrtBitSdr) != 0u && std::isfinite(snap.lastSdr) && snap.lastSdr >= 0.0) {
        fallbackNits = snap.lastSdr;
    }
    const double saneNits = (hasSdr && std::isfinite(curSdr) && curSdr >= 0.0)
        ? (curSdr > 0.0 ? curSdr : fallbackNits) : fallbackNits;
    const double saneLim = (hasLim && std::isfinite(curLim) && curLim > 0.0)
        ? curLim : ((std::isfinite(snap.lastLim) && snap.lastLim > 0.0) ? snap.lastLim : 500.0);
    const double saneInd = (hasInd && std::isfinite(curInd) && curInd >= 0.0) ? curInd : 0.0;
    const double bootAmb = ((snap.everSetMask & kNmV2BrtBitAmb) != 0u && std::isfinite(snap.lastAmb) && snap.lastAmb >= 0.0)
        ? snap.lastAmb : 100.0;

    {
        NmV2ScopedInternalRestage _bootRestageScope;
        objc_call_setter(d, "setPotentialHeadroom:", 1.0);
        objc_call_setter(d, "setHeadroom:", 1.0);
        if ((snap.stagedMask & kNmV2BrtBitSdr) == 0u && (!hasSdr || !std::isfinite(curSdr) || curSdr < 0.0)) {
            objc_call_setter(d, "setSDRBrightness:", saneNits);
        }
        objc_call_setter(d, "setBrightness:", saneNits);
        objc_call_setter(d, "setFilteredBrightness:", saneNits);
        objc_call_setter(d, "setDigitalBrightness:", saneNits);
        if ((snap.stagedMask & kNmV2BrtBitMaxBrt) == 0u) objc_call_setter(d, "setMaximumBrightness:", 500.0);
        if ((snap.stagedMask & kNmV2BrtBitBrtLim) == 0u && (!hasLim || !std::isfinite(curLim) || curLim <= 0.0)) {
            objc_call_setter(d, "setBrightnessLimit:", saneLim);
        }
        if ((snap.stagedMask & kNmV2BrtBitIndBrt) == 0u && (!hasInd || !std::isfinite(curInd) || curInd < 0.0)) {
            objc_call_setter(d, "setIndicatorBrightness:", saneInd);
        }
        if ((snap.stagedMask & kNmV2BrtBitIndBrtLim) == 0u) objc_call_setter(d, "setIndicatorBrightnessLimit:", 500.0);
        if (hasAmb ? !(std::isfinite(curAmb) && curAmb >= 0.0) : ((snap.stagedMask & kNmV2BrtBitAmb) == 0u)) {
            objc_call_setter(d, "setAmbient:", bootAmb);
        }
        if ((snap.stagedMask & kNmV2BrtBitFiltAmb) == 0u) objc_call_setter(d, "setFilteredAmbient:", bootAmb);
        objc_call_setter(d, "setLowAmbientStrength:", 0.0);
        objc_call_setter(d, "setHighAmbientStrength:", 0.0);
        objc_call_setter(d, "setContrastPreservation:", 0.0);
        if (!alreadyLatched || !hasCe || !std::isfinite(curCe) || curCe < 0.0) {
            objc_call_setter(d, "setContrastEnhancer:", 0.0);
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

static thread_local uint32_t sSetterWrapDepth = 0u;

__attribute__((noinline)) static void swizzle_one_sim_class_on_deep_stack(SimObjcClass *targetCls,
                                                                          SimObjcClass *baseCls,
                                                                          uint32_t slotIdx) {
    volatile uint64_t canary[64];
    for (int i = 0; i < 64; ++i) canary[i] = 0xB650000000000000ULL | uint64_t(i);

    auto swizzleOwnGetter = [targetCls, slotIdx](const char *selName, double nanFallback, bool trackNits) {
        auto it = targetCls->ownGetters.find(selName);
        if (it == targetCls->ownGetters.end()) return; // Inherited from superclass -> do NOT double-wrap!
        auto origFn = it->second;
        gSimSwizzledClasses[slotIdx].rawGetters[selName] = origFn;
        it->second = [origFn, nanFallback, trackNits](const SimDisplayInstance *selfObj) -> float {
            const float v = origFn(selfObj);
            if (!std::isfinite(v) || v < 0.0f) {
                return trackNits ? static_cast<float>(nm_v2_resolve_fallback_nits())
                                 : static_cast<float>(nanFallback);
            }
            if (trackNits && v > 0.0f) gNmV2WsLastGoodNits.store(v, std::memory_order_relaxed);
            return v;
        };
    };

    auto swizzleOwnSetter = [targetCls](const char *selName,
                                        double nanFallback,
                                        double negFallback,
                                        bool trackNits,
                                        double minAllowed = 0.0) {
        auto it = targetCls->ownSetters.find(selName);
        if (it == targetCls->ownSetters.end()) return; // Inherited from superclass -> do NOT double-wrap!
        const uint32_t fieldBit = nm_v2_ca_brt_field_bit(selName);
        auto origFn = it->second;
        it->second = [origFn, nanFallback, negFallback, trackNits, minAllowed, fieldBit](
                         SimDisplayInstance *selfObj, float v) {
            ++sSetterWrapDepth;
            if (sSetterWrapDepth > selfObj->setterWrapperDepthMax) {
                selfObj->setterWrapperDepthMax = sSetterWrapDepth;
            }
            float clean = v;
            if (!(std::isfinite(v) && static_cast<double>(v) >= minAllowed)) {
                if (std::isnan(v)) {
                    clean = trackNits ? static_cast<float>(nm_v2_resolve_fallback_nits())
                                      : static_cast<float>(lookup_last_field(selfObj, fieldBit, nanFallback));
                } else {
                    clean = static_cast<float>(negFallback);
                }
            } else if (trackNits && v > 0.0f && sNmV2InInternalRestage == 0u) {
                gNmV2WsLastGoodNits.store(v, std::memory_order_relaxed);
            }
            if (fieldBit != 0u && sNmV2InInternalRestage == 0u) {
                note_staged_field(selfObj, fieldBit, clean);
            }
            origFn(selfObj, clean);
            --sSetterWrapDepth;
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
    for (uint32_t i = 0u; i < gSimSwizzledClassCount; ++i) {
        if (gSimSwizzledClasses[i].cls == targetCls) return;
    }
    assert(gSimSwizzledClassCount < kMaxSimSwizzledClasses);
    const uint32_t slot = gSimSwizzledClassCount++;
    gSimSwizzledClasses[slot].cls = targetCls;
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

static void populate_base_ca_display_class(SimObjcClass &cls, bool withReadableGetters) {
    cls.name = "CAWindowServerDisplay";
    cls.ownSetters["setSDRBrightness:"] = [](SimDisplayInstance *s, float v) { s->staged.sdr = v; };
    cls.ownSetters["setBrightness:"] = [](SimDisplayInstance *s, float v) { s->staged.swapBrt = v; };
    cls.ownSetters["setFilteredBrightness:"] = [](SimDisplayInstance *s, float v) { s->staged.filtBrt = v; };
    cls.ownSetters["setDigitalBrightness:"] = [](SimDisplayInstance *s, float v) { s->staged.digBrt = v; };
    cls.ownSetters["setMaximumBrightness:"] = [](SimDisplayInstance *s, float v) { s->staged.maxBrt = v; };
    cls.ownSetters["setBrightnessLimit:"] = [](SimDisplayInstance *s, float v) { s->staged.limit = v; };
    cls.ownSetters["setIndicatorBrightness:"] = [](SimDisplayInstance *s, float v) { s->staged.indBrt = v; };
    cls.ownSetters["setIndicatorBrightnessLimit:"] = [](SimDisplayInstance *s, float v) { s->staged.indLim = v; };
    cls.ownSetters["setAmbient:"] = [](SimDisplayInstance *s, float v) { s->ambSetterCalls++; s->staged.ambLux = v; };
    cls.ownSetters["setFilteredAmbient:"] = [](SimDisplayInstance *s, float v) { s->staged.filtAmb = v; };
    cls.ownSetters["setPotentialHeadroom:"] = [](SimDisplayInstance *s, float v) { s->staged.potHeadroom = v; };
    cls.ownSetters["setHeadroom:"] = [](SimDisplayInstance *s, float v) { s->staged.headroom = v; };
    cls.ownSetters["setLowAmbientStrength:"] = [](SimDisplayInstance *s, float v) { s->staged.lowAmbStr = v; };
    cls.ownSetters["setHighAmbientStrength:"] = [](SimDisplayInstance *s, float v) { s->staged.highAmbStr = v; };
    cls.ownSetters["setContrastPreservation:"] = [](SimDisplayInstance *s, float v) { s->staged.contrastPres = v; };
    cls.ownSetters["setContrastEnhancer:"] = [](SimDisplayInstance *s, float v) { s->staged.contrastEnh = v; };
    if (withReadableGetters) {
        cls.ownGetters["SDRBrightness"] = [](const SimDisplayInstance *s) { return s->committed.sdr; };
        cls.ownGetters["brightnessLimit"] = [](const SimDisplayInstance *s) { return s->committed.limit; };
        cls.ownGetters["indicatorBrightness"] = [](const SimDisplayInstance *s) { return s->committed.indBrt; };
        cls.ownGetters["ambient"] = [](const SimDisplayInstance *s) { return s->committed.ambLux; };
        cls.ownGetters["contrastEnhancer"] = [](const SimDisplayInstance *s) { return s->committed.contrastEnh; };
    }
    cls.ownCommitWithBlock = [](SimDisplayInstance *s, int *err, CompletionBlock blk) {
        if (err) *err = 0;
        s->applyCppCommit(&s->baseCommitCalls, std::move(blk));
        return true;
    };
    cls.ownForceCommitWithBlock = [](SimDisplayInstance *s, int *err, CompletionBlock blk) {
        if (err) *err = 0;
        s->applyCppCommit(&s->baseCommitCalls, std::move(blk));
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
    gNmV2WsLastGoodNits.store(0.0, std::memory_order_relaxed);
    gMockIoregMilliNits.store(138015, std::memory_order_relaxed);
    gNmV2WsAnyDisplayLatched.store(false, std::memory_order_relaxed);
    gFakeClockUs.store(1000000ULL, std::memory_order_relaxed);
}

} // namespace

int main() {
    // =========================================================================
    // Suite 1:Concrete Subclass CAWindowServerIOMFBDisplay : CAWindowServerDisplay
    //         overriding commitBrightness:withBlock:, forceCommitBrightness:withBlock:,
    //         setBrightnessLimit:, setAmbient:, & update (plus dynamically loaded subclass)
    // =========================================================================
    reset_global_state();
    SimObjcClass baseCls;
    populate_base_ca_display_class(baseCls, /*withReadableGetters=*/false);

    SimObjcClass iomfbSubCls;
    iomfbSubCls.name = "CAWindowServerIOMFBDisplay";
    iomfbSubCls.superCls = &baseCls;
    // Subclass overrides commitBrightness:withBlock:, forceCommitBrightness:withBlock:, setBrightnessLimit:, setAmbient:, update
    // while inheriting setSDRBrightness:, setContrastEnhancer:, etc. from baseCls!
    iomfbSubCls.ownSetters["setBrightnessLimit:"] = [](SimDisplayInstance *s, float v) { s->staged.limit = v; };
    iomfbSubCls.ownSetters["setAmbient:"] = [](SimDisplayInstance *s, float v) { s->ambSetterCalls++; s->staged.ambLux = v; };
    iomfbSubCls.ownCommitWithBlock = [](SimDisplayInstance *s, int *err, CompletionBlock blk) {
        if (err) *err = 0;
        s->applyCppCommit(&s->subCommitCalls, std::move(blk));
        return true;
    };
    iomfbSubCls.ownForceCommitWithBlock = [](SimDisplayInstance *s, int *err, CompletionBlock blk) {
        if (err) *err = 0;
        s->applyCppCommit(&s->subCommitCalls, std::move(blk));
        return true;
    };
    iomfbSubCls.ownUpdate = [](SimDisplayInstance *) {};

    gSimRuntimeClassList = {&baseCls, &iomfbSubCls};
    swizzle_all_loaded_subclasses(&baseCls);
    clobber_stack_after_init();

    SimDisplayInstance subDisp;
    subDisp.isa = &iomfbSubCls;

    // Frame 1 NMV2CommandBuffer commit BEFORE Swap #1 -> commits on concrete subclass!
    clamp_one_display(&subDisp, &baseCls, true);
    subDisp.simulateIomfbSwap();
    assert(subDisp.subCommitCalls == 1u && subDisp.baseCommitCalls == 0u);
    assert(subDisp.swapCount == 1u && subDisp.swapBrightnessNanLines == 0u && subDisp.swapAnyScalarNanLines == 0u);
    // Inherited setter (setSDRBrightness:) and overridden setter (setBrightnessLimit:) MUST each wrap strictly ONCE (depth == 1)!
    assert(subDisp.setterWrapperDepthMax == 1u);
    assert(std::fabs(subDisp.committed.sdr - 138.015f) < 1e-2f);
    assert(std::fabs(subDisp.committed.contrastEnh - 0.0f) < 1e-5f);

    // =========================================================================
    // Suite 2: Exact V64 Live Hardware Reproduction (08:56:00.639 limit=414.828..414.162,
    //          08:57:02 whitePoint fade, 08:59:12.722 ambient=37) under QuartzCore Delta-Swap
    // =========================================================================
    int err = 0;
    // 08:56:00.639..672: corebrightnessd ramps BrightnessLimit 414.828 -> 414.162 WITHOUT calling setSDRBrightness:!
    const float limitRamp[] = {414.828f, 414.663f, 414.496f, 414.329f, 414.162f};
    for (float limVal : limitRamp) {
        advance_us(8333ULL);
        objc_call_setter(&subDisp, "setBrightnessLimit:", limVal);
        assert(lookup_commit2(subDisp.isa, false)(&subDisp, &err, nullptr) && err == 0);
        subDisp.simulateIomfbSwap();
    }
    assert(subDisp.swapBrightnessNanLines == 0u && subDisp.swapAnyScalarNanLines == 0u);
    assert(std::fabs(subDisp.committed.limit - 414.162f) < 1e-2f);
    assert(std::fabs(subDisp.committed.sdr - 138.015f) < 1e-2f);

    // 08:57:02: 200-frame whitePoint adaptation fade with ZERO scalar setters called!
    for (int wpStep = 1; wpStep <= 200; ++wpStep) {
        advance_us(8333ULL);
        subDisp.staged.whitePoint0 = 0.3127f + 0.0001f * static_cast<float>(wpStep);
        assert(lookup_commit2(subDisp.isa, false)(&subDisp, &err, nullptr) && err == 0);
        subDisp.simulateIomfbSwap();
    }
    assert(subDisp.swapBrightnessNanLines == 0u && subDisp.swapAnyScalarNanLines == 0u);
    // Verify 1-ULP ping-pong has ZERO drift after 205 consecutive non-SDR commits!
    assert(std::fabs(subDisp.committed.sdr - 138.015f) < 1e-3f);
    assert(std::fabs(subDisp.committed.limit - 414.162f) < 1e-3f);

    // 08:59:12.722: ambient lux = 37 committed WITHOUT setSDRBrightness: or setBrightnessLimit:!
    advance_us(8333ULL);
    objc_call_setter(&subDisp, "setAmbient:", 37.0);
    assert(lookup_commit2(subDisp.isa, false)(&subDisp, &err, nullptr) && err == 0);
    subDisp.simulateIomfbSwap();
    assert(subDisp.swapBrightnessNanLines == 0u && subDisp.swapAnyScalarNanLines == 0u);
    assert(std::fabs(subDisp.committed.ambLux - 37.0f) < 1e-2f);
    assert(std::fabs(subDisp.committed.limit - 414.162f) < 1e-2f);
    assert(std::fabs(subDisp.committed.sdr - 138.015f) < 1e-2f);

    // Negative -1.0f contrastEnhancer injection -> clamped to 0.0f (never rejected to NaN!)
    objc_call_setter(&subDisp, "setContrastEnhancer:", -1.0);
    assert(lookup_commit2(subDisp.isa, false)(&subDisp, &err, nullptr) && err == 0);
    subDisp.simulateIomfbSwap();
    assert(subDisp.swapBrightnessNanLines == 0u && subDisp.swapAnyScalarNanLines == 0u);
    assert(std::fabs(subDisp.committed.contrastEnh) < 1e-5f);

    // =========================================================================
    // Suite 3: Direct C++ CARenderServer _XCommitBrightness Partial Wipe Self-Healing
    //          (wiping 7 of 8 fields to NaN in C++, healed before next swap!)
    // =========================================================================
    reset_global_state();
    SimObjcClass cppDispCls;
    populate_base_ca_display_class(cppDispCls, /*withReadableGetters=*/true);
    SimObjcClass lateDynamicSubCls;
    lateDynamicSubCls.name = "CAWindowServerDynamicLocalDisplay";
    lateDynamicSubCls.superCls = &cppDispCls;
    lateDynamicSubCls.ownCommitWithBlock = [](SimDisplayInstance *s, int *e, CompletionBlock b) {
        if (e) *e = 0;
        s->applyCppCommit(&s->subCommitCalls, std::move(b));
        return true;
    };
    // Note: lateDynamicSubCls is NOT in gSimRuntimeClassList at init — tests dynamic first-sight swizzling!
    gSimRuntimeClassList = {&cppDispCls};
    swizzle_all_loaded_subclasses(&cppDispCls);
    clobber_stack_after_init();

    SimDisplayInstance cppDisp;
    cppDisp.isa = &lateDynamicSubCls;
    clamp_one_display(&cppDisp, &cppDispCls, true);
    cppDisp.simulateIomfbSwap();
    assert(cppDisp.subCommitCalls == 1u && cppDisp.swapBrightnessNanLines == 0u);

    // Steady 120 Hz frames when healthy MUST NOT trigger extra heal commits!
    for (int f = 0; f < 20; ++f) {
        NmV2ScopedExternalUpdateDepth _extScope;
        advance_us(8333ULL);
        clamp_one_display(&cppDisp, &cppDispCls, true);
        cppDisp.simulateIomfbSwap();
    }
    assert(cppDisp.subCommitCalls == 1u && cppDisp.swapBrightnessNanLines == 0u);

    // Direct C++ _XCommitBrightness partial update #1: limit = 414.828, wiping 7 other fields to NaN!
    cppDisp.simulateDirectCppPartialCommit(/*newLimit=*/414.828f, /*newAmbient=*/NAN);
    assert(std::isnan(cppDisp.committed.sdr) && std::isnan(cppDisp.committed.ambLux));
    // Pre-swap clamp heals all 8 fields back to finite while preserving limit = 414.828!
    lookup_update(cppDisp.isa)(&cppDisp);
    cppDisp.simulateIomfbSwap();
    assert(cppDisp.swapBrightnessNanLines == 0u && cppDisp.swapAnyScalarNanLines == 0u);
    assert(std::fabs(cppDisp.committed.sdr - 138.015f) < 1e-2f);
    assert(std::fabs(cppDisp.committed.limit - 414.828f) < 1e-2f);
    assert(std::fabs(cppDisp.committed.ambLux - 100.0f) < 1e-2f);

    // Direct C++ _XCommitBrightness partial update #2: ambient = 37, wiping 7 other fields (incl. limit & sdr) to NaN!
    cppDisp.simulateDirectCppPartialCommit(/*newLimit=*/NAN, /*newAmbient=*/37.0f);
    assert(std::isnan(cppDisp.committed.sdr) && std::isnan(cppDisp.committed.limit));
    {
        NmV2ScopedExternalUpdateDepth _extScope;
        clamp_one_display(&cppDisp, &cppDispCls, true);
    }
    cppDisp.simulateIomfbSwap();
    assert(cppDisp.swapBrightnessNanLines == 0u && cppDisp.swapAnyScalarNanLines == 0u);
    assert(std::fabs(cppDisp.committed.sdr - 138.015f) < 1e-2f);
    assert(std::fabs(cppDisp.committed.limit - 414.828f) < 1e-2f);
    assert(std::fabs(cppDisp.committed.ambLux - 37.0f) < 1e-2f);
    assert(std::fabs(cppDisp.committed.contrastEnh - 0.0f) < 1e-5f);

    // =========================================================================
    // Suite 4: ci_build_v64.py run_ws_display_brightness_host_test Compatibility Gate
    // =========================================================================
    reset_global_state();
    gMockIoregMilliNits.store(245000, std::memory_order_relaxed);
    SimObjcClass ciMockCls;
    populate_base_ca_display_class(ciMockCls, /*withReadableGetters=*/true);
    gSimRuntimeClassList = {&ciMockCls};
    swizzle_all_loaded_subclasses(&ciMockCls);
    clobber_stack_after_init();

    SimDisplayInstance d1;
    d1.isa = &ciMockCls;
    d1.committed.ambLux = 0.0f; // Real hardware starts with finite 0.0 -> setAmbient: MUST be skipped!
    clamp_one_display(&d1, &ciMockCls, false);
    assert(d1.baseCommitCalls == 0u && d1.ambSetterCalls == 0u);

    {
        NmV2ScopedExternalUpdateDepth _extScope;
        clamp_one_display(&d1, &ciMockCls, true);
    }
    assert(d1.baseCommitCalls == 1u && d1.ambSetterCalls == 0u);
    assert(std::fabs(d1.committed.sdr - 245.0f) < 1e-2f);

    // 10 idle 120 Hz beginExternalUpdate: frames -> 0 duplicate commits!
    for (int f = 0; f < 10; ++f) {
        NmV2ScopedExternalUpdateDepth _extScope;
        clamp_one_display(&d1, &ciMockCls, true);
    }
    assert(d1.baseCommitCalls == 1u);

    // setAmbient:NAN when amb started at 0.0 without ever calling setAmbient: MUST resolve to 100.0!
    objc_call_setter(&d1, "setAmbient:", NAN);
    assert(std::fabs(d1.staged.ambLux - 100.0f) < 1e-2f);

    // Slider & dim-to-zero transitions (57.84 -> 3.196 -> 0.0)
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

    std::puts("PASS V65 Concrete-Subclass, C++-Commit Self-Healing & Delta-Swap 0-NaN brightness suite");
    return 0;
}
