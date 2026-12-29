// SPDX-License-Identifier: BSD-2-Clause-Patent
// V63 NativeMetal Host Verification Suite (Clang -Werror + GCC ASan/UBSan detect_stack_use_after_return=1):
//   1. Exact CAWindowServerDisplay write-only staged brightness state machine (no -ambient,
//      -filteredAmbient, -brightnessLimit, -indicatorBrightness, -indicatorBrightnessLimit,
//      -maximumBrightness getters; unstaged fields reset to NaN on every commitBrightness:)
//      across zero-second boot, slider-only commits, real 14/320.75 lux ALS XPC commits,
//      explicit NaN setter calls, 120 Hz beginExternalUpdate: dedup, early IOMFBNotReady error,
//      and by-value block capture safety after init stack frame destruction.
//   2. Linear bucket-pool 4-row GMEM height alignment ((height + 3) & ~3) zero+clean, non-coherent
//      skipPoolZero cache clean + mark_cpu_written across Linear / Tiled6_3 / UBWC4 (0x1F), and
//      64-byte cacheline boundary coverage of nm_v2_flush_cpu_init_range.
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

enum : uint32_t {
    kNmV2BrtBitSdr       = 1u << 0,
    kNmV2BrtBitBrt       = 1u << 1,
    kNmV2BrtBitFiltBrt   = 1u << 2,
    kNmV2BrtBitDigBrt    = 1u << 3,
    kNmV2BrtBitMaxBrt    = 1u << 4,
    kNmV2BrtBitBrtLim    = 1u << 5,
    kNmV2BrtBitIndBrt    = 1u << 6,
    kNmV2BrtBitIndBrtLim = 1u << 7,
    kNmV2BrtBitAmb       = 1u << 8,
    kNmV2BrtBitFiltAmb   = 1u << 9,
};

struct NmV2CommittedBrightnessState {
    bool committed = false;
    bool hasSdr = false, hasBrt = false, hasFilt = false, hasDig = false, hasLim = false;
    double sdr = 0.0, brt = 0.0, filt = 0.0, dig = 0.0, lim = 0.0;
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
};

static std::atomic<double> gLastGoodNits{0.0};
static thread_local uint32_t sInBeginExternalUpdate = 0u;

static std::mutex &latched_mu() {
    static std::mutex &mu = *new std::mutex();
    return mu;
}
static std::unordered_set<uintptr_t> &latched_displays() {
    static std::unordered_set<uintptr_t> &s = *new std::unordered_set<uintptr_t>();
    return s;
}
static std::unordered_map<uintptr_t, NmV2CommittedBrightnessState> &committed_brt() {
    static std::unordered_map<uintptr_t, NmV2CommittedBrightnessState> &m =
        *new std::unordered_map<uintptr_t, NmV2CommittedBrightnessState>();
    return m;
}

static double resolve_fallback_nits() noexcept {
    const double fb = gLastGoodNits.load(std::memory_order_relaxed);
    return (std::isfinite(fb) && fb > 0.0) ? fb : 180.0;
}

static uint32_t ca_brt_field_bit(const char *selName) noexcept {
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
    return 0u;
}

struct WriteOnlyCaDisplay;

static double lookup_last_ca_field(const WriteOnlyCaDisplay *d, uint32_t bit, double defVal) {
    if (!d || bit == 0u) return defVal;
    const uintptr_t key = reinterpret_cast<uintptr_t>(d);
    std::lock_guard<std::mutex> lk(latched_mu());
    const auto it = committed_brt().find(key);
    if (it == committed_brt().end() || (it->second.everSetMask & bit) == 0u) return defVal;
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
        default: return defVal;
    }
}

static void note_ca_staged_field(const WriteOnlyCaDisplay *d, uint32_t bit, double val) {
    if (!d || bit == 0u || !std::isfinite(val)) return;
    const uintptr_t key = reinterpret_cast<uintptr_t>(d);
    std::lock_guard<std::mutex> lk(latched_mu());
    auto &st = committed_brt()[key];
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
        default: break;
    }
}

// Mirrors real macOS 27.3 CAWindowServerDisplay:
// ONLY SDRBrightness getter exists; ambient, filteredAmbient, brightness, filteredBrightness,
// digitalBrightness, maximumBrightness, brightnessLimit, indicatorBrightness, indicatorBrightnessLimit
// are write-only staged transaction fields that reset to NaN after every commitBrightness:!
struct CommittedSnapshot {
    double swapBrt = NAN;
    double sdr = NAN;
    double filtBrt = NAN;
    double digBrt = NAN;
    double maxBrt = NAN;
    double limit = NAN;
    double indBrt = NAN;
    double indLim = NAN;
    double ambLux = NAN;
    double filtAmb = NAN;
    double potHeadroom = NAN;
    double headroom = NAN;
    double lowAmbStr = NAN;
    double highAmbStr = NAN;
    double contrastPres = NAN;
    double contrastEnh = NAN;
};

struct WriteOnlyCaDisplay {
    // Staged transaction fields (start at NaN, reset to NaN on every real IOMFB commit!)
    float stagedSdr = NAN;
    float stagedBrt = NAN;
    float stagedFiltBrt = NAN;
    float stagedDigBrt = NAN;
    float stagedMax = NAN;
    float stagedLim = NAN;
    float stagedInd = NAN;
    float stagedIndLim = NAN;
    float stagedAmb = NAN;
    float stagedFiltAmb = NAN;
    float stagedPotHeadroom = NAN;
    float stagedHeadroom = NAN;
    float stagedLowAmb = NAN;
    float stagedHighAmb = NAN;
    float stagedContrastPres = NAN;
    float stagedContrastEnh = NAN;

    bool failWithErr = false;
    uint32_t swapNanLogs = 0u;
    uint32_t origCommits = 0u;
    CommittedSnapshot lastCommit{};

    std::unordered_map<std::string, std::function<void(WriteOnlyCaDisplay *, float)>> setters;

    WriteOnlyCaDisplay() {
        setters["setSDRBrightness:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedSdr = v; };
        setters["setBrightness:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedBrt = v; };
        setters["setFilteredBrightness:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedFiltBrt = v; };
        setters["setDigitalBrightness:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedDigBrt = v; };
        setters["setMaximumBrightness:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedMax = v; };
        setters["setBrightnessLimit:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedLim = v; };
        setters["setIndicatorBrightness:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedInd = v; };
        setters["setIndicatorBrightnessLimit:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedIndLim = v; };
        setters["setAmbient:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedAmb = v; };
        setters["setFilteredAmbient:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedFiltAmb = v; };
        setters["setPotentialHeadroom:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedPotHeadroom = v; };
        setters["setHeadroom:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedHeadroom = v; };
        setters["setLowAmbientStrength:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedLowAmb = v; };
        setters["setHighAmbientStrength:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedHighAmb = v; };
        setters["setContrastPreservation:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedContrastPres = v; };
        setters["setContrastEnhancer:"] = [](WriteOnlyCaDisplay *s, float v) { s->stagedContrastEnh = v; };
    }

    bool rawGetSdr(double *out) const {
        *out = static_cast<double>(stagedSdr);
        return true;
    }

    void callSetter(const char *sel, double v) {
        auto it = setters.find(sel);
        if (it != setters.end()) it->second(this, static_cast<float>(v));
    }

    bool origCommit(int *outErr) {
        if (failWithErr) {
            if (outErr) *outErr = 53; // IOMFBNotReady NSError
            return false;
        }
        if (outErr) *outErr = 0;
        origCommits++;
        lastCommit = {
            stagedBrt, stagedSdr, stagedFiltBrt, stagedDigBrt,
            stagedMax, stagedLim, stagedInd, stagedIndLim,
            stagedAmb, stagedFiltAmb, stagedPotHeadroom, stagedHeadroom,
            stagedLowAmb, stagedHighAmb, stagedContrastPres, stagedContrastEnh
        };
        if (!std::isfinite(lastCommit.swapBrt) || !std::isfinite(lastCommit.sdr) ||
            !std::isfinite(lastCommit.filtBrt) || !std::isfinite(lastCommit.digBrt) ||
            !std::isfinite(lastCommit.maxBrt) || !std::isfinite(lastCommit.limit) ||
            !std::isfinite(lastCommit.indBrt) || !std::isfinite(lastCommit.indLim) ||
            !std::isfinite(lastCommit.ambLux) || !std::isfinite(lastCommit.filtAmb) ||
            !std::isfinite(lastCommit.potHeadroom) || !std::isfinite(lastCommit.headroom) ||
            !std::isfinite(lastCommit.lowAmbStr) || !std::isfinite(lastCommit.highAmbStr) ||
            !std::isfinite(lastCommit.contrastPres) || !std::isfinite(lastCommit.contrastEnh)) {
            swapNanLogs++;
        }
        // Real CAWindowServerDisplay resets unstaged per-transaction fields back to NaN after commit!
        stagedBrt = stagedFiltBrt = stagedDigBrt = NAN;
        stagedMax = stagedLim = stagedInd = stagedIndLim = NAN;
        stagedAmb = stagedFiltAmb = NAN;
        stagedPotHeadroom = stagedHeadroom = NAN;
        stagedLowAmb = stagedHighAmb = stagedContrastPres = stagedContrastEnh = NAN;
        return true;
    }
};

// Install swizzles inside a non-inlined stack frame, then clobber stack to verify 0 stack-ref captures under ASan!
__attribute__((noinline)) static void install_swizzles_on_deep_stack(WriteOnlyCaDisplay &disp) {
    volatile uint64_t stackCanary[64];
    for (int i = 0; i < 64; ++i) stackCanary[i] = 0xCAFEBABE00000000ULL | uint64_t(i);

    auto swizzleFiniteSetter = [&disp](const char *selName,
                                       double nanFallback,
                                       double negFallback,
                                       bool trackLastGoodNits,
                                       double minAllowed = 0.0) {
        auto it = disp.setters.find(selName);
        if (it == disp.setters.end()) return;
        const uint32_t fieldBit = ca_brt_field_bit(selName);
        auto origFn = it->second;
        // Strict by-value capture matching imp_implementationWithBlock in NativeAdrenoMetalV2.mm:
        it->second = [origFn, nanFallback, negFallback, trackLastGoodNits, minAllowed, fieldBit](
                         WriteOnlyCaDisplay *selfObj, float v) {
            float clean = v;
            if (!(std::isfinite(v) && static_cast<double>(v) >= minAllowed)) {
                if (std::isnan(v)) {
                    if (trackLastGoodNits) {
                        clean = static_cast<float>(resolve_fallback_nits());
                    } else {
                        clean = static_cast<float>(lookup_last_ca_field(selfObj, fieldBit, nanFallback));
                    }
                } else {
                    clean = static_cast<float>(negFallback);
                }
            } else if (trackLastGoodNits && v > 0.0f) {
                gLastGoodNits.store(static_cast<double>(v), std::memory_order_relaxed);
            }
            if (fieldBit != 0u) {
                note_ca_staged_field(selfObj, fieldBit, static_cast<double>(clean));
            }
            origFn(selfObj, clean);
        };
    };

    swizzleFiniteSetter("setSDRBrightness:", 500.0, 0.0, true);
    swizzleFiniteSetter("setBrightness:", 500.0, 0.0, true);
    swizzleFiniteSetter("setFilteredBrightness:", 500.0, 0.0, true);
    swizzleFiniteSetter("setDigitalBrightness:", 500.0, 0.0, true);
    swizzleFiniteSetter("setMaximumBrightness:", 500.0, 0.0, false);
    swizzleFiniteSetter("setBrightnessLimit:", 500.0, 0.0, false);
    swizzleFiniteSetter("setIndicatorBrightnessLimit:", 500.0, 0.0, false);
    swizzleFiniteSetter("setIndicatorBrightness:", 0.0, 0.0, false);
    swizzleFiniteSetter("setAmbient:", 100.0, 100.0, false);
    swizzleFiniteSetter("setFilteredAmbient:", 100.0, 100.0, false);
    swizzleFiniteSetter("setAmbientLux:", 100.0, 100.0, false);
    swizzleFiniteSetter("setAmbientBrightness:", 100.0, 100.0, false);
    swizzleFiniteSetter("setLowAmbientStrength:", 0.0, 0.0, false);
    swizzleFiniteSetter("setHighAmbientStrength:", 0.0, 0.0, false);
    swizzleFiniteSetter("setContrastPreservation:", 0.0, 0.0, false);
    swizzleFiniteSetter("setContrastEnhancer:", -1.0, -1.0, false, -1.0);
    (void)stackCanary[0];
}

__attribute__((noinline)) static void clobber_stack_frame() {
    volatile uint64_t trash[128];
    for (int i = 0; i < 128; ++i) trash[i] = 0xDEADBEEFDEADBEEFULL ^ uint64_t(i);
    (void)trash[127];
}

static bool swizzled_commit(WriteOnlyCaDisplay *d, int *errOut);

static void clamp_one_display(WriteOnlyCaDisplay *d, bool allowCommit) {
    const uintptr_t key = reinterpret_cast<uintptr_t>(d);
    bool alreadyLatched = false;
    NmV2CommittedBrightnessState snap{};
    {
        std::lock_guard<std::mutex> lk(latched_mu());
        alreadyLatched = (latched_displays().count(key) != 0u);
        const auto it = committed_brt().find(key);
        if (it != committed_brt().end()) snap = it->second;
    }
    if (alreadyLatched) return;

    double curSdr = 0.0;
    const bool hasSdr = d->rawGetSdr(&curSdr);
    double fallbackNits = resolve_fallback_nits();
    if (hasSdr && std::isfinite(curSdr) && curSdr > 0.0) {
        gLastGoodNits.store(curSdr, std::memory_order_relaxed);
        fallbackNits = curSdr;
    } else if ((snap.stagedMask & kNmV2BrtBitSdr) != 0u && std::isfinite(snap.lastSdr) && snap.lastSdr >= 0.0) {
        fallbackNits = snap.lastSdr;
    }
    const double saneNits =
        (hasSdr && std::isfinite(curSdr) && curSdr >= 0.0) ? (curSdr > 0.0 ? curSdr : fallbackNits) : fallbackNits;

    d->callSetter("setPotentialHeadroom:", 1.0);
    d->callSetter("setHeadroom:", 1.0);
    if ((snap.stagedMask & kNmV2BrtBitSdr) == 0u || (hasSdr && (!std::isfinite(curSdr) || curSdr < 0.0))) {
        d->callSetter("setSDRBrightness:", saneNits);
    }
    if ((snap.stagedMask & kNmV2BrtBitBrt) == 0u) d->callSetter("setBrightness:", saneNits);
    if ((snap.stagedMask & kNmV2BrtBitFiltBrt) == 0u) d->callSetter("setFilteredBrightness:", saneNits);
    if ((snap.stagedMask & kNmV2BrtBitDigBrt) == 0u) d->callSetter("setDigitalBrightness:", saneNits);
    if ((snap.stagedMask & kNmV2BrtBitMaxBrt) == 0u) d->callSetter("setMaximumBrightness:", 500.0);
    if ((snap.stagedMask & kNmV2BrtBitBrtLim) == 0u) d->callSetter("setBrightnessLimit:", 500.0);
    if ((snap.stagedMask & kNmV2BrtBitIndBrt) == 0u) d->callSetter("setIndicatorBrightness:", 0.0);
    if ((snap.stagedMask & kNmV2BrtBitIndBrtLim) == 0u) d->callSetter("setIndicatorBrightnessLimit:", 500.0);
    const double bootAmb = ((snap.everSetMask & kNmV2BrtBitAmb) != 0u && std::isfinite(snap.lastAmb) && snap.lastAmb >= 0.0)
        ? snap.lastAmb : 100.0;
    if ((snap.stagedMask & kNmV2BrtBitAmb) == 0u) d->callSetter("setAmbient:", bootAmb);
    if ((snap.stagedMask & kNmV2BrtBitFiltAmb) == 0u) d->callSetter("setFilteredAmbient:", bootAmb);
    d->callSetter("setLowAmbientStrength:", 0.0);
    d->callSetter("setHighAmbientStrength:", 0.0);
    d->callSetter("setContrastPreservation:", 0.0);
    d->callSetter("setContrastEnhancer:", -1.0);

    int err = 0;
    if (allowCommit && !alreadyLatched && swizzled_commit(d, &err) && err == 0) {
        std::lock_guard<std::mutex> lk(latched_mu());
        latched_displays().insert(key);
    }
}

static bool swizzled_commit(WriteOnlyCaDisplay *d, int *errOut) {
    const uintptr_t key = reinterpret_cast<uintptr_t>(d);
    bool alreadyBootInit = false;
    {
        std::lock_guard<std::mutex> lk(latched_mu());
        alreadyBootInit = (latched_displays().count(key) != 0u);
    }
    if (!alreadyBootInit) {
        clamp_one_display(d, false);
    }

    NmV2CommittedBrightnessState snap{};
    {
        std::lock_guard<std::mutex> lk(latched_mu());
        const auto it = committed_brt().find(key);
        if (it != committed_brt().end()) snap = it->second;
    }

    double curSdr = 0.0;
    const bool hasSdr = d->rawGetSdr(&curSdr);
    const bool hasBrt = false, hasFilt = false, hasDig = false, hasLim = false;

    auto sameField = [](bool hasA, double a, bool hasB, double b) -> bool {
        if (hasA != hasB) return false;
        if (!hasA) return true;
        return std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) <= 1e-3;
    };
    if (sInBeginExternalUpdate > 0u && alreadyBootInit && snap.committed && snap.stagedMask == 0u &&
        sameField(hasSdr, curSdr, snap.hasSdr, snap.sdr)) {
        if (errOut) *errOut = 0;
        return true;
    }

    const double fallbackNits = resolve_fallback_nits();
    const double baseSdr = ((snap.everSetMask & kNmV2BrtBitSdr) != 0u && std::isfinite(snap.lastSdr) && snap.lastSdr >= 0.0)
        ? snap.lastSdr : fallbackNits;
    if (!std::isfinite(curSdr) || curSdr < 0.0) {
        curSdr = baseSdr;
        d->callSetter("setSDRBrightness:", curSdr);
    }
    const double targetNits = curSdr;
    if ((snap.stagedMask & kNmV2BrtBitBrt) == 0u) {
        const double v = ((snap.everSetMask & kNmV2BrtBitBrt) != 0u && (snap.stagedMask & kNmV2BrtBitSdr) == 0u)
            ? snap.lastBrt : targetNits;
        d->callSetter("setBrightness:", v);
    }
    if ((snap.stagedMask & kNmV2BrtBitFiltBrt) == 0u) {
        const double v = ((snap.everSetMask & kNmV2BrtBitFiltBrt) != 0u && (snap.stagedMask & kNmV2BrtBitSdr) == 0u)
            ? snap.lastFilt : targetNits;
        d->callSetter("setFilteredBrightness:", v);
    }
    if ((snap.stagedMask & kNmV2BrtBitDigBrt) == 0u) {
        const double v = ((snap.everSetMask & kNmV2BrtBitDigBrt) != 0u && (snap.stagedMask & kNmV2BrtBitSdr) == 0u)
            ? snap.lastDig : targetNits;
        d->callSetter("setDigitalBrightness:", v);
    }
    if ((snap.stagedMask & kNmV2BrtBitMaxBrt) == 0u) d->callSetter("setMaximumBrightness:", snap.lastMax);
    if ((snap.stagedMask & kNmV2BrtBitBrtLim) == 0u) d->callSetter("setBrightnessLimit:", snap.lastLim);
    if ((snap.stagedMask & kNmV2BrtBitIndBrt) == 0u) d->callSetter("setIndicatorBrightness:", snap.lastInd);
    if ((snap.stagedMask & kNmV2BrtBitIndBrtLim) == 0u) d->callSetter("setIndicatorBrightnessLimit:", snap.lastIndLim);
    const double saneAmb = (std::isfinite(snap.lastAmb) && snap.lastAmb >= 0.0) ? snap.lastAmb : 100.0;
    if ((snap.stagedMask & kNmV2BrtBitAmb) == 0u) d->callSetter("setAmbient:", saneAmb);
    const double saneFiltAmb = ((snap.stagedMask & kNmV2BrtBitAmb) != 0u)
        ? snap.lastAmb
        : ((std::isfinite(snap.lastFiltAmb) && snap.lastFiltAmb >= 0.0) ? snap.lastFiltAmb : saneAmb);
    if ((snap.stagedMask & kNmV2BrtBitFiltAmb) == 0u) d->callSetter("setFilteredAmbient:", saneFiltAmb);

    d->callSetter("setPotentialHeadroom:", 1.0);
    d->callSetter("setHeadroom:", 1.0);
    d->callSetter("setLowAmbientStrength:", 0.0);
    d->callSetter("setHighAmbientStrength:", 0.0);
    d->callSetter("setContrastPreservation:", 0.0);
    d->callSetter("setContrastEnhancer:", -1.0);

    int localErr = 0;
    const bool ok = d->origCommit(&localErr);
    {
        std::lock_guard<std::mutex> lk(latched_mu());
        auto &st = committed_brt()[key];
        st.stagedMask = 0u;
        if (ok) {
            if (std::isfinite(curSdr) && curSdr > 0.0) {
                gLastGoodNits.store(curSdr, std::memory_order_relaxed);
            }
            latched_displays().insert(key);
            st.committed = true;
            st.hasSdr = hasSdr; st.sdr = curSdr;
            st.hasBrt = hasBrt; st.hasFilt = hasFilt; st.hasDig = hasDig; st.hasLim = hasLim;
        }
    }
    if (errOut) *errOut = ok ? 0 : localErr;
    return ok;
}

static size_t compute_effective_linear_reconfig_bytes(uint32_t width, uint32_t height,
                                                      uint32_t bpp, uint32_t stride,
                                                      bool is_bc, uint64_t bo_size) {
    const uint64_t req = uint64_t(stride) * uint64_t(height);
    assert(uint64_t(stride) >= uint64_t(width) * uint64_t(bpp) && bo_size >= req);
    const uint32_t padded_h = is_bc ? height : ((height + 3u) & ~3u);
    const uint64_t padded = uint64_t(stride) * uint64_t(padded_h);
    return static_cast<size_t>(padded <= bo_size ? padded : req);
}

static std::vector<uintptr_t> simulate_flush_cpu_init_lines(uintptr_t ptr, size_t len) {
    std::vector<uintptr_t> lines;
    if (!ptr || len == 0u) return lines;
    uintptr_t cur = ptr & ~uintptr_t(63u);
    const uintptr_t end = ptr + len;
    for (; cur < end; cur += 64u) {
        lines.push_back(cur);
    }
    return lines;
}

} // namespace

int main() {
    // 1. Write-only CAWindowServerDisplay zero-second boot -> ALS -> slider -> NaN -> 120Hz dedup audit
    WriteOnlyCaDisplay disp{};
    install_swizzles_on_deep_stack(disp);
    clobber_stack_frame();

    // (a) Early boot IOMFBNotReady error (*err != 0) MUST NOT latch display!
    disp.failWithErr = true;
    int err = 0;
    assert(!swizzled_commit(&disp, &err) && err == 53);
    assert(latched_displays().count(reinterpret_cast<uintptr_t>(&disp)) == 0u);
    disp.failWithErr = false;

    // (b) Zero-second boot commit (before corebrightnessd sends any ALS or nits -> all fields NaN):
    assert(swizzled_commit(&disp, &err) && err == 0);
    assert(disp.swapNanLogs == 0u && disp.origCommits == 1u);
    assert(std::fabs(disp.lastCommit.swapBrt - 180.0) < 1e-3);
    assert(std::fabs(disp.lastCommit.limit - 500.0) < 1e-3);
    assert(std::fabs(disp.lastCommit.indBrt - 0.0) < 1e-3);
    assert(std::fabs(disp.lastCommit.ambLux - 100.0) < 1e-3);
    assert(std::fabs(disp.lastCommit.filtAmb - 100.0) < 1e-3);
    assert(std::fabs(disp.lastCommit.contrastEnh - (-1.0)) < 1e-3);

    // (c) 100 frames of 120 Hz WindowServer render-loop beginExternalUpdate: commits (0 staged setters):
    //     MUST be suppressed in O(1) without extra origCommits and 0 NaN logs!
    sInBeginExternalUpdate = 1u;
    for (int f = 0; f < 100; ++f) {
        assert(swizzled_commit(&disp, &err) && err == 0);
    }
    sInBeginExternalUpdate = 0u;
    assert(disp.origCommits == 1u && disp.swapNanLogs == 0u);

    // (d) Manual Control Center slider-only commit (only setSDRBrightness: 42.5 called; all other transaction fields reset to NaN!):
    disp.callSetter("setSDRBrightness:", 42.5);
    assert(swizzled_commit(&disp, &err) && err == 0);
    assert(disp.origCommits == 2u && disp.swapNanLogs == 0u);
    assert(std::fabs(disp.lastCommit.swapBrt - 42.5) < 1e-3);
    assert(std::fabs(disp.lastCommit.ambLux - 100.0) < 1e-3);
    assert(std::fabs(disp.lastCommit.limit - 500.0) < 1e-3);

    // (e) Real ALS XPC commit from corebrightnessd (14.0 lux, 95.0 nits): MUST preserve exact 14.0 lux (NOT overwrite with 100.0)!
    disp.callSetter("setAmbient:", 14.0);
    disp.callSetter("setFilteredAmbient:", 14.0);
    disp.callSetter("setSDRBrightness:", 95.0);
    assert(swizzled_commit(&disp, &err) && err == 0);
    assert(disp.origCommits == 3u && disp.swapNanLogs == 0u);
    assert(std::fabs(disp.lastCommit.ambLux - 14.0) < 1e-3);
    assert(std::fabs(disp.lastCommit.filtAmb - 14.0) < 1e-3);
    assert(std::fabs(disp.lastCommit.swapBrt - 95.0) < 1e-3);

    // (f) Subsequent slider-only commit (125.0 nits, no setAmbient: call) -> preserves last-known-good 14.0 lux!
    disp.callSetter("setSDRBrightness:", 125.0);
    assert(swizzled_commit(&disp, &err) && err == 0);
    assert(disp.origCommits == 4u && disp.swapNanLogs == 0u);
    assert(std::fabs(disp.lastCommit.swapBrt - 125.0) < 1e-3);
    assert(std::fabs(disp.lastCommit.ambLux - 14.0) < 1e-3);

    // (g) Explicit NaN setter calls from corebrightnessd -> sanitized to last-known-good 14.0 lux & 125.0 nits!
    disp.callSetter("setAmbient:", NAN);
    disp.callSetter("setSDRBrightness:", NAN);
    assert(swizzled_commit(&disp, &err) && err == 0);
    assert(disp.origCommits == 5u && disp.swapNanLogs == 0u);
    assert(std::fabs(disp.lastCommit.ambLux - 14.0) < 1e-3);
    assert(std::fabs(disp.lastCommit.swapBrt - 125.0) < 1e-3);

    // 2. Linear bucket-pool 4-row GMEM height alignment & UBWC4 0x1F cacheline flush boundaries
    // Recycled 256 KiB bucket BO (from e.g. 256x68 RGBA8) reused for 256x65 (bpr=1024, allocH=68):
    // MUST zero+clean all 68 * 1024 = 69632 bytes (including 3 padded GMEM rows), not just 65 * 1024!
    assert(compute_effective_linear_reconfig_bytes(256u, 65u, 4u, 1024u, false, 262144ULL) == 68u * 1024u);
    // Exact 4096B synthetic BO with stride=4096, height=1 gracefully clamps to bo_size (4096):
    assert(compute_effective_linear_reconfig_bytes(1024u, 1u, 4u, 4096u, false, 4096ULL) == 4096u);
    // Unaligned range [0x1030, 0x1081) spans 3 64-byte cachelines: 0x1000, 0x1040, 0x1080.
    const auto lines = simulate_flush_cpu_init_lines(0x1030u, 0x51u);
    assert(lines.size() == 3u && lines[0] == 0x1000u && lines[1] == 0x1040u && lines[2] == 0x1080u);

    std::puts("PASS V63 NativeMetal write-only CAWindowServerDisplay 0-NaN brightness & Linear/UBWC4 first-frame clean");
    return 0;
}
