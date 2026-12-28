// SPDX-License-Identifier: BSD-2-Clause-Patent
// V64 Zero-Line Boot commitBrightness:withBlock: swap brightness: nan Host Verification Suite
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

static std::atomic<double> gNmV2WsLastGoodNits{0.0};
static std::atomic<bool> gNmV2WsAnyDisplayLatched{false};
static thread_local uint32_t sNmV2InBeginExternalUpdate = 0u;
static thread_local uint32_t sNmV2InInternalRestage = 0u;
static thread_local uint32_t sNmV2InSwizzledCommit = 0u;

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
    return (std::isfinite(fb) && fb > 0.0) ? fb : 180.0;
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
    return 0u;
}

struct Mac27CaDisplay;

static double nm_v2_lookup_last_ca_field(const Mac27CaDisplay *d, uint32_t bit, double defVal) {
    if (!d || bit == 0u) return defVal;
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
        default: return defVal;
    }
}

static void nm_v2_note_ca_staged_field(const Mac27CaDisplay *d, uint32_t bit, double val) {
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
        default: break;
    }
}

struct IomfbBrightnessState {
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

    bool anyNan() const noexcept {
        return !std::isfinite(swapBrt) || !std::isfinite(sdr) ||
               !std::isfinite(filtBrt) || !std::isfinite(digBrt) ||
               !std::isfinite(maxBrt) || !std::isfinite(limit) ||
               !std::isfinite(indBrt) || !std::isfinite(indLim) ||
               !std::isfinite(ambLux) || !std::isfinite(filtAmb) ||
               !std::isfinite(potHeadroom) || !std::isfinite(headroom) ||
               !std::isfinite(lowAmbStr) || !std::isfinite(highAmbStr) ||
               !std::isfinite(contrastPres) || !std::isfinite(contrastEnh);
    }
};

using CompletionBlock = std::function<void()>;

// Exact model of macOS 27.3 CAWindowServerDisplay + IOMFBDisplay::swap:
// - Write-only staged transaction fields start at NaN and reset to NaN after every real commit.
// - Active IOMFB swap state ALSO starts at all-NaN (causing "Display 1 swap brightness: nan" on
//   every swap until an actual commitBrightness* pushes finite values into activeIomfb!).
// - Can be configured to expose ONLY 2-arg commitBrightness:withBlock: & forceCommitBrightness:withBlock:
//   (hasLegacy1ArgCommit == false, matching macOS 27.3!), OR also 1-arg commitBrightness: delegating
//   to 2-arg commitBrightness:withBlock: to test mutual-delegation re-entrancy!
struct Mac27CaDisplay {
    IomfbBrightnessState staged{};
    IomfbBrightnessState activeIomfb{};

    bool hasLegacy1ArgCommit = false;
    bool legacy1ArgDelegatesTo2Arg = false;
    bool failWithIomfbNotReady = false;
    bool failWithoutWritingErr = false;
    bool requireNonNilBlock = false;

    uint32_t swapCount = 0u;
    uint32_t swapNanLines = 0u;
    uint32_t origCommit2Calls = 0u;
    uint32_t origForceCommit2Calls = 0u;
    uint32_t origForceCommit1Calls = 0u;
    uint32_t origCommit1Calls = 0u;

    std::unordered_map<std::string, std::function<void(Mac27CaDisplay *, float)>> setters;
    std::function<bool(Mac27CaDisplay *, int *, CompletionBlock)> commitWithBlockImp;
    std::function<bool(Mac27CaDisplay *, int *, CompletionBlock)> forceCommitWithBlockImp;
    std::function<bool(Mac27CaDisplay *, int *)> forceCommit1Imp;
    std::function<bool(Mac27CaDisplay *, int *)> commit1Imp;

    std::function<bool(Mac27CaDisplay *, int *, CompletionBlock)> origCommitWithBlock;
    std::function<bool(Mac27CaDisplay *, int *, CompletionBlock)> origForceCommitWithBlock;
    std::function<bool(Mac27CaDisplay *, int *)> origForceCommit1;
    std::function<bool(Mac27CaDisplay *, int *)> origCommit1;

    explicit Mac27CaDisplay(bool enableLegacy1Arg = false, bool delegate1To2 = false)
        : hasLegacy1ArgCommit(enableLegacy1Arg), legacy1ArgDelegatesTo2Arg(delegate1To2) {
        setters["setSDRBrightness:"] = [](Mac27CaDisplay *s, float v) { s->staged.sdr = v; };
        setters["setBrightness:"] = [](Mac27CaDisplay *s, float v) { s->staged.swapBrt = v; };
        setters["setFilteredBrightness:"] = [](Mac27CaDisplay *s, float v) { s->staged.filtBrt = v; };
        setters["setDigitalBrightness:"] = [](Mac27CaDisplay *s, float v) { s->staged.digBrt = v; };
        setters["setMaximumBrightness:"] = [](Mac27CaDisplay *s, float v) { s->staged.maxBrt = v; };
        setters["setBrightnessLimit:"] = [](Mac27CaDisplay *s, float v) { s->staged.limit = v; };
        setters["setIndicatorBrightness:"] = [](Mac27CaDisplay *s, float v) { s->staged.indBrt = v; };
        setters["setIndicatorBrightnessLimit:"] = [](Mac27CaDisplay *s, float v) { s->staged.indLim = v; };
        setters["setAmbient:"] = [](Mac27CaDisplay *s, float v) { s->staged.ambLux = v; };
        setters["setFilteredAmbient:"] = [](Mac27CaDisplay *s, float v) { s->staged.filtAmb = v; };
        setters["setPotentialHeadroom:"] = [](Mac27CaDisplay *s, float v) { s->staged.potHeadroom = v; };
        setters["setHeadroom:"] = [](Mac27CaDisplay *s, float v) { s->staged.headroom = v; };
        setters["setLowAmbientStrength:"] = [](Mac27CaDisplay *s, float v) { s->staged.lowAmbStr = v; };
        setters["setHighAmbientStrength:"] = [](Mac27CaDisplay *s, float v) { s->staged.highAmbStr = v; };
        setters["setContrastPreservation:"] = [](Mac27CaDisplay *s, float v) { s->staged.contrastPres = v; };
        setters["setContrastEnhancer:"] = [](Mac27CaDisplay *s, float v) { s->staged.contrastEnh = v; };

        auto hwApply = [](Mac27CaDisplay *s, int *outErr, CompletionBlock blk, uint32_t *counter) -> bool {
            if (s->failWithIomfbNotReady) {
                if (outErr && !s->failWithoutWritingErr) *outErr = 53;
                return false;
            }
            if (s->requireNonNilBlock && !blk) {
                return false;
            }
            if (outErr) *outErr = 0;
            (*counter)++;
            s->activeIomfb = s->staged;
            if (s->activeIomfb.anyNan()) {
                s->swapNanLines++;
            }
            // Real CAWindowServerDisplay resets unstaged per-transaction fields back to NaN!
            const double keepSdr = s->staged.sdr;
            s->staged = IomfbBrightnessState{};
            s->staged.sdr = keepSdr;
            if (blk) blk();
            return true;
        };

        commitWithBlockImp = [hwApply](Mac27CaDisplay *s, int *err, CompletionBlock blk) {
            return hwApply(s, err, std::move(blk), &s->origCommit2Calls);
        };
        forceCommitWithBlockImp = [hwApply](Mac27CaDisplay *s, int *err, CompletionBlock blk) {
            return hwApply(s, err, std::move(blk), &s->origForceCommit2Calls);
        };
        forceCommit1Imp = [hwApply](Mac27CaDisplay *s, int *err) {
            return hwApply(s, err, nullptr, &s->origForceCommit1Calls);
        };
        if (hasLegacy1ArgCommit) {
            commit1Imp = [hwApply](Mac27CaDisplay *s, int *err) {
                if (s->legacy1ArgDelegatesTo2Arg) {
                    s->origCommit1Calls++;
                    return s->commitWithBlockImp(s, err, nullptr);
                }
                return hwApply(s, err, nullptr, &s->origCommit1Calls);
            };
        }
    }

    bool rawGetSdr(double *out) const noexcept {
        *out = staged.sdr;
        return true;
    }
    void callSetter(const char *sel, double v) {
        auto it = setters.find(sel);
        if (it != setters.end()) it->second(this, static_cast<float>(v));
    }
    void simulateDisplaySwap() {
        swapCount++;
        if (activeIomfb.anyNan()) {
            swapNanLines++;
        }
    }
};

static void clamp_one_ca_display(Mac27CaDisplay *d, bool allowCommit);

static bool invoke_orig_commit(Mac27CaDisplay *d, uint32_t kind, int *localErr, CompletionBlock blk) {
    switch (kind) {
        case kNmV2CommitSelWithBlk:
            return d->origCommitWithBlock(d, localErr, std::move(blk));
        case kNmV2ForceCommitWithBlk:
            return d->origForceCommitWithBlock(d, localErr, std::move(blk));
        case kNmV2ForceCommitSel1:
            return d->origForceCommit1(d, localErr);
        case kNmV2CommitSel1:
        default:
            return d->origCommit1 ? d->origCommit1(d, localErr) : true;
    }
}

static bool swizzled_commit_ex(Mac27CaDisplay *d,
                               uint32_t kind,
                               bool isForce,
                               int *errOut,
                               CompletionBlock commitBlock) {
    if (!d) {
        if (errOut) *errOut = 0;
        return true;
    }
    if (sNmV2InSwizzledCommit > 0u) {
        int innerErr = 0;
        const bool innerOk = invoke_orig_commit(d, kind, &innerErr, std::move(commitBlock));
        if (errOut) *errOut = innerOk ? 0 : innerErr;
        return innerOk;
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
        clamp_one_ca_display(d, false);
    }

    double curSdr = 0.0;
    const bool hasSdr = d->rawGetSdr(&curSdr);
    const bool hasBrt = false, hasFilt = false, hasDig = false, hasLim = false;

    // Step A: ALWAYS restage unstaged write-only fields BEFORE any dedup check!
    {
        NmV2ScopedInternalRestage _restageScope;
        const double fallbackNits = nm_v2_resolve_fallback_nits();
        const double baseSdr = ((snap.everSetMask & kNmV2BrtBitSdr) != 0u &&
                                std::isfinite(snap.lastSdr) && snap.lastSdr >= 0.0)
            ? snap.lastSdr
            : fallbackNits;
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
        const double saneMax = (std::isfinite(snap.lastMax) && snap.lastMax > 0.0) ? snap.lastMax : 500.0;
        if ((snap.stagedMask & kNmV2BrtBitMaxBrt) == 0u) d->callSetter("setMaximumBrightness:", saneMax);
        const double saneLim = (std::isfinite(snap.lastLim) && snap.lastLim > 0.0) ? snap.lastLim : 500.0;
        if ((snap.stagedMask & kNmV2BrtBitBrtLim) == 0u) d->callSetter("setBrightnessLimit:", saneLim);
        const double saneInd = (std::isfinite(snap.lastInd) && snap.lastInd >= 0.0) ? snap.lastInd : 0.0;
        if ((snap.stagedMask & kNmV2BrtBitIndBrt) == 0u) d->callSetter("setIndicatorBrightness:", saneInd);
        const double saneIndLim = (std::isfinite(snap.lastIndLim) && snap.lastIndLim > 0.0) ? snap.lastIndLim : 500.0;
        if ((snap.stagedMask & kNmV2BrtBitIndBrtLim) == 0u) d->callSetter("setIndicatorBrightnessLimit:", saneIndLim);

        const double saneAmb = ((snap.everSetMask & kNmV2BrtBitAmb) != 0u &&
                                std::isfinite(snap.lastAmb) && snap.lastAmb >= 0.0)
            ? snap.lastAmb
            : 100.0;
        if ((snap.stagedMask & kNmV2BrtBitAmb) == 0u) d->callSetter("setAmbient:", saneAmb);
        const double saneFiltAmb = ((snap.stagedMask & kNmV2BrtBitAmb) != 0u)
            ? snap.lastAmb
            : (((snap.everSetMask & kNmV2BrtBitFiltAmb) != 0u &&
                std::isfinite(snap.lastFiltAmb) && snap.lastFiltAmb >= 0.0)
                   ? snap.lastFiltAmb
                   : saneAmb);
        if ((snap.stagedMask & kNmV2BrtBitFiltAmb) == 0u) d->callSetter("setFilteredAmbient:", saneFiltAmb);

        d->callSetter("setPotentialHeadroom:", 1.0);
        d->callSetter("setHeadroom:", 1.0);
        d->callSetter("setLowAmbientStrength:", 0.0);
        d->callSetter("setHighAmbientStrength:", 0.0);
        d->callSetter("setContrastPreservation:", 0.0);
        d->callSetter("setContrastEnhancer:", -1.0);
    }

    auto sameField = [](bool hasA, double a, bool hasB, double b) -> bool {
        if (hasA != hasB) return false;
        if (!hasA) return true;
        return std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) <= 1e-3;
    };
    if (!isForce && !commitBlock &&
        sNmV2InBeginExternalUpdate > 0u && alreadyBootInit && snap.committed && snap.stagedMask == 0u &&
        sameField(hasSdr, curSdr, snap.hasSdr, snap.sdr)) {
        if (errOut) *errOut = 0;
        return true;
    }

    int localErr = 0;
    bool ok = false;
    {
        NmV2ScopedSwizzledCommitDepth _commitScope;
        ok = invoke_orig_commit(d, kind, &localErr, std::move(commitBlock));
    }

    {
        std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
        auto &st = nm_v2_committed_brt()[key];
        st.stagedMask = 0u;
        if (ok) {
            if (std::isfinite(curSdr) && curSdr > 0.0) {
                gNmV2WsLastGoodNits.store(curSdr, std::memory_order_relaxed);
            }
            nm_v2_latched_displays().insert(key);
            gNmV2WsAnyDisplayLatched.store(true, std::memory_order_release);
            st.committed = true;
            st.hasSdr = hasSdr; st.sdr = curSdr;
            st.hasBrt = hasBrt; st.hasFilt = hasFilt; st.hasDig = hasDig; st.hasLim = hasLim;
        }
    }
    if (errOut) *errOut = ok ? 0 : localErr;
    return ok;
}

static bool commit_ca_display_brightness(Mac27CaDisplay *d) {
    if (!d) return false;
    int err = 0;
    if (d->forceCommitWithBlockImp) {
        if (d->forceCommitWithBlockImp(d, &err, nullptr)) return true;
        err = 0;
        if (d->forceCommitWithBlockImp(d, &err, []() {})) return true;
    }
    if (d->commitWithBlockImp) {
        err = 0;
        if (d->commitWithBlockImp(d, &err, nullptr)) return true;
        err = 0;
        if (d->commitWithBlockImp(d, &err, []() {})) return true;
    }
    if (d->commit1Imp) {
        err = 0;
        return d->commit1Imp(d, &err);
    }
    return false;
}

static void clamp_one_ca_display(Mac27CaDisplay *d, bool allowCommit) {
    if (!d) return;
    const uintptr_t key = reinterpret_cast<uintptr_t>(d);
    bool alreadyLatched = false;
    NmV2CommittedBrightnessState snap{};
    {
        std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
        alreadyLatched = (nm_v2_latched_displays().count(key) != 0u);
        const auto it = nm_v2_committed_brt().find(key);
        if (it != nm_v2_committed_brt().end()) snap = it->second;
    }
    if (alreadyLatched) return;

    double curSdr = 0.0;
    const bool hasSdr = d->rawGetSdr(&curSdr);
    double fallbackNits = nm_v2_resolve_fallback_nits();
    if (hasSdr && std::isfinite(curSdr) && curSdr > 0.0) {
        gNmV2WsLastGoodNits.store(curSdr, std::memory_order_relaxed);
        fallbackNits = curSdr;
    } else if ((snap.stagedMask & kNmV2BrtBitSdr) != 0u && std::isfinite(snap.lastSdr) && snap.lastSdr >= 0.0) {
        fallbackNits = snap.lastSdr;
    }
    const double saneNits =
        (hasSdr && std::isfinite(curSdr) && curSdr >= 0.0) ? (curSdr > 0.0 ? curSdr : fallbackNits) : fallbackNits;

    {
        NmV2ScopedInternalRestage _bootRestageScope;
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
        const double bootAmb = ((snap.everSetMask & kNmV2BrtBitAmb) != 0u &&
                                std::isfinite(snap.lastAmb) && snap.lastAmb >= 0.0)
            ? snap.lastAmb : 100.0;
        if ((snap.stagedMask & kNmV2BrtBitAmb) == 0u) d->callSetter("setAmbient:", bootAmb);
        if ((snap.stagedMask & kNmV2BrtBitFiltAmb) == 0u) d->callSetter("setFilteredAmbient:", bootAmb);
        d->callSetter("setLowAmbientStrength:", 0.0);
        d->callSetter("setHighAmbientStrength:", 0.0);
        d->callSetter("setContrastPreservation:", 0.0);
        d->callSetter("setContrastEnhancer:", -1.0);
    }

    if (allowCommit && !alreadyLatched && commit_ca_display_brightness(d)) {
        std::lock_guard<std::mutex> lk(nm_v2_latched_displays_mu());
        nm_v2_latched_displays().insert(key);
        gNmV2WsAnyDisplayLatched.store(true, std::memory_order_release);
    }
}

__attribute__((noinline)) static void install_v64_swizzles_on_deep_stack(Mac27CaDisplay &disp) {
    volatile uint64_t canary[64];
    for (int i = 0; i < 64; ++i) canary[i] = 0xA5A5F00D00000000ULL | uint64_t(i);

    auto swizzleFiniteSetter = [&disp](const char *selName,
                                       double nanFallback,
                                       double negFallback,
                                       bool trackLastGoodNits,
                                       double minAllowed = 0.0) {
        auto it = disp.setters.find(selName);
        if (it == disp.setters.end()) return;
        const uint32_t fieldBit = nm_v2_ca_brt_field_bit(selName);
        auto origFn = it->second;
        // Strict by-value capture matching imp_implementationWithBlock in NativeAdrenoMetalV2.mm:
        it->second = [origFn, nanFallback, negFallback, trackLastGoodNits, minAllowed, fieldBit](
                         Mac27CaDisplay *selfObj, float v) {
            float clean = v;
            if (!(std::isfinite(v) && static_cast<double>(v) >= minAllowed)) {
                if (std::isnan(v)) {
                    if (trackLastGoodNits) {
                        clean = static_cast<float>(nm_v2_resolve_fallback_nits());
                    } else {
                        clean = static_cast<float>(nm_v2_lookup_last_ca_field(selfObj, fieldBit, nanFallback));
                    }
                } else {
                    clean = static_cast<float>(negFallback);
                }
            } else if (trackLastGoodNits && v > 0.0f && sNmV2InInternalRestage == 0u) {
                gNmV2WsLastGoodNits.store(static_cast<double>(v), std::memory_order_relaxed);
            }
            if (fieldBit != 0u && sNmV2InInternalRestage == 0u) {
                nm_v2_note_ca_staged_field(selfObj, fieldBit, static_cast<double>(clean));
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

    disp.origCommitWithBlock = disp.commitWithBlockImp;
    disp.commitWithBlockImp = [](Mac27CaDisplay *selfObj, int *err, CompletionBlock blk) {
        return swizzled_commit_ex(selfObj, kNmV2CommitSelWithBlk, false, err, std::move(blk));
    };
    disp.origForceCommitWithBlock = disp.forceCommitWithBlockImp;
    disp.forceCommitWithBlockImp = [](Mac27CaDisplay *selfObj, int *err, CompletionBlock blk) {
        return swizzled_commit_ex(selfObj, kNmV2ForceCommitWithBlk, true, err, std::move(blk));
    };
    disp.origForceCommit1 = disp.forceCommit1Imp;
    disp.forceCommit1Imp = [](Mac27CaDisplay *selfObj, int *err) {
        return swizzled_commit_ex(selfObj, kNmV2ForceCommitSel1, true, err, nullptr);
    };
    if (disp.commit1Imp) {
        disp.origCommit1 = disp.commit1Imp;
        disp.commit1Imp = [](Mac27CaDisplay *selfObj, int *err) {
            return swizzled_commit_ex(selfObj, kNmV2CommitSel1, false, err, nullptr);
        };
    }
    (void)canary[63];
}

__attribute__((noinline)) static void clobber_stack_after_init() {
    volatile uint64_t trash[128];
    for (int i = 0; i < 128; ++i) trash[i] = 0xDEADBEEFCAFEBABEULL ^ uint64_t(i);
    (void)trash[0];
}

} // namespace

int main() {
    // =========================================================================
    // Suite 1: Pre-first-commit boot swaps (#1..10) on macOS 27.3 display that
    //          ONLY implements 2-arg commitBrightness:withBlock: & forceCommitBrightness:withBlock:
    // =========================================================================
    gNmV2WsLastGoodNits.store(0.0, std::memory_order_relaxed);
    gNmV2WsAnyDisplayLatched.store(false, std::memory_order_relaxed);
    Mac27CaDisplay disp(/*enableLegacy1Arg=*/false);
    install_v64_swizzles_on_deep_stack(disp);
    clobber_stack_after_init();

    // Constructor-time clamp with allowCommit=false stages defaults without committing yet
    clamp_one_ca_display(&disp, false);
    assert(nm_v2_latched_displays().count(reinterpret_cast<uintptr_t>(&disp)) == 0u);

    // Early frame-0 IOMFBNotReady failure MUST NOT latch display!
    disp.failWithIomfbNotReady = true;
    {
        NmV2ScopedExternalUpdateDepth _extScope;
        clamp_one_ca_display(&disp, true);
    }
    assert(nm_v2_latched_displays().count(reinterpret_cast<uintptr_t>(&disp)) == 0u);
    assert(!gNmV2WsAnyDisplayLatched.load());
    disp.failWithIomfbNotReady = false;

    // Frame 1 beginExternalUpdate: BEFORE Swap #1 -> performs initial 2-arg forceCommitBrightness:withBlock:
    // so activeIomfb is 100% finite BEFORE Swap #1!
    for (int frame = 0; frame < 10; ++frame) {
        NmV2ScopedExternalUpdateDepth _extScope;
        clamp_one_ca_display(&disp, true);
        disp.simulateDisplaySwap();
    }
    assert(disp.swapCount == 10u && disp.swapNanLines == 0u);
    assert(disp.origForceCommit2Calls == 1u && disp.origCommit2Calls == 0u);
    assert(gNmV2WsAnyDisplayLatched.load());
    assert(std::fabs(disp.activeIomfb.swapBrt - 180.0) < 1e-3);
    assert(std::fabs(disp.activeIomfb.limit - 500.0) < 1e-3);
    assert(std::fabs(disp.activeIomfb.indBrt - 0.0) < 1e-3);
    assert(std::fabs(disp.activeIomfb.ambLux - 100.0) < 1e-3);
    assert(std::fabs(disp.activeIomfb.filtAmb - 100.0) < 1e-3);
    assert(std::fabs(disp.activeIomfb.contrastEnh - (-1.0)) < 1e-3);

    // =========================================================================
    // Suite 2: corebrightnessd 2-arg commitBrightness:withBlock: WITHOUT setAmbient:
    // =========================================================================
    int err = -1;
    uint32_t blockCallbacks = 0u;
    disp.callSetter("setSDRBrightness:", 92.5);
    assert(disp.commitWithBlockImp(&disp, &err, [&]() { ++blockCallbacks; }));
    assert(err == 0 && blockCallbacks == 1u && disp.origCommit2Calls == 1u && disp.swapNanLines == 0u);
    assert(std::fabs(disp.activeIomfb.swapBrt - 92.5) < 1e-3);
    assert(std::fabs(disp.activeIomfb.ambLux - 100.0) < 1e-3);
    assert(std::fabs(disp.activeIomfb.filtAmb - 100.0) < 1e-3);
    assert(nm_v2_committed_brt()[reinterpret_cast<uintptr_t>(&disp)].stagedMask == 0u);

    // =========================================================================
    // Suite 3: Restage-BEFORE-dedup inside 120 Hz beginExternalUpdate:
    // =========================================================================
    // After Suite 2's commit, disp.staged.ambLux was reset to NaN by CAWindowServerDisplay.
    assert(std::isnan(disp.staged.ambLux));
    {
        NmV2ScopedExternalUpdateDepth _extScope;
        // Render-loop duplicate commit with 0 new setters staged: MUST restage staged.ambLux=100.0
        // BEFORE deduplicating origCommit2Calls!
        assert(disp.commitWithBlockImp(&disp, &err, nullptr) && err == 0);
        assert(disp.origCommit2Calls == 1u); // deduplicated!
        assert(!disp.staged.anyNan() && std::fabs(disp.staged.ambLux - 100.0) < 1e-3);

        // Even inside beginExternalUpdate:, a non-nil withBlock MUST NEVER be skipped!
        assert(disp.commitWithBlockImp(&disp, &err, [&]() { ++blockCallbacks; }) && err == 0);
        assert(blockCallbacks == 2u && disp.origCommit2Calls == 2u && disp.swapNanLines == 0u);

        // And forceCommitBrightness:withBlock: MUST NEVER be skipped!
        assert(disp.forceCommitWithBlockImp(&disp, &err, [&]() { ++blockCallbacks; }) && err == 0);
        assert(blockCallbacks == 3u && disp.origForceCommit2Calls == 2u && disp.swapNanLines == 0u);
    }

    // =========================================================================
    // Suite 4: Real ALS transitions (100 -> 161 -> 14 -> 320 lux) + slider-only + NaN
    // =========================================================================
    // 100 -> 161 lux (matching V63 live ShengAlsHidService CurrentLuxValue=161!)
    disp.callSetter("setAmbient:", 161.0);
    disp.callSetter("setFilteredAmbient:", 161.0);
    disp.callSetter("setSDRBrightness:", 210.0);
    assert(disp.commitWithBlockImp(&disp, &err, [&]() { ++blockCallbacks; }) && err == 0);
    assert(disp.swapNanLines == 0u && std::fabs(disp.activeIomfb.ambLux - 161.0) < 1e-3);
    assert(std::fabs(disp.activeIomfb.swapBrt - 210.0) < 1e-3);

    // Slider-only commit omitting setAmbient: -> MUST restage lastAmb = 161.0!
    disp.callSetter("setSDRBrightness:", 140.0);
    assert(disp.commitWithBlockImp(&disp, &err, nullptr) && err == 0);
    assert(disp.swapNanLines == 0u && std::fabs(disp.activeIomfb.ambLux - 161.0) < 1e-3);
    assert(std::fabs(disp.activeIomfb.swapBrt - 140.0) < 1e-3);

    // 161 -> 14 lux (omitting setFilteredAmbient: -> saneFiltAmb tracks 14.0!)
    disp.callSetter("setAmbient:", 14.0);
    assert(disp.forceCommitWithBlockImp(&disp, &err, nullptr) && err == 0);
    assert(disp.swapNanLines == 0u && std::fabs(disp.activeIomfb.ambLux - 14.0) < 1e-3);
    assert(std::fabs(disp.activeIomfb.filtAmb - 14.0) < 1e-3);

    // 1-arg forceCommitBrightness: omitting setAmbient: -> preserves 14.0 lux!
    disp.callSetter("setSDRBrightness:", 65.0);
    assert(disp.forceCommit1Imp(&disp, &err) && err == 0);
    assert(disp.origForceCommit1Calls == 1u && disp.swapNanLines == 0u);
    assert(std::fabs(disp.activeIomfb.ambLux - 14.0) < 1e-3);
    assert(std::fabs(disp.activeIomfb.swapBrt - 65.0) < 1e-3);

    // 14 -> 320 lux
    disp.callSetter("setAmbient:", 320.0);
    disp.callSetter("setFilteredAmbient:", 320.0);
    disp.callSetter("setSDRBrightness:", 310.0);
    assert(disp.commitWithBlockImp(&disp, &err, nullptr) && err == 0);
    assert(disp.swapNanLines == 0u && std::fabs(disp.activeIomfb.ambLux - 320.0) < 1e-3);
    assert(std::fabs(disp.activeIomfb.filtAmb - 320.0) < 1e-3);
    assert(std::fabs(disp.activeIomfb.swapBrt - 310.0) < 1e-3);

    // Explicit NaN setter injection -> sanitized to last-known-good 320.0 lux & 310.0 nits!
    disp.callSetter("setAmbient:", NAN);
    disp.callSetter("setSDRBrightness:", NAN);
    assert(disp.commitWithBlockImp(&disp, &err, nullptr) && err == 0);
    assert(disp.swapNanLines == 0u && std::fabs(disp.activeIomfb.ambLux - 320.0) < 1e-3);
    assert(std::fabs(disp.activeIomfb.swapBrt - 310.0) < 1e-3);

    // =========================================================================
    // Suite 5: Mutual delegation re-entrancy (1-arg commitBrightness: -> 2-arg commitBrightness:withBlock:)
    // =========================================================================
    Mac27CaDisplay delDisp(/*enableLegacy1Arg=*/true, /*delegate1To2=*/true);
    install_v64_swizzles_on_deep_stack(delDisp);
    clobber_stack_after_init();
    delDisp.callSetter("setAmbient:", 250.0);
    delDisp.callSetter("setSDRBrightness:", 195.0);
    assert(delDisp.commit1Imp(&delDisp, &err) && err == 0);
    assert(delDisp.origCommit1Calls == 1u && delDisp.origCommit2Calls == 1u && delDisp.swapNanLines == 0u);
    assert(std::fabs(delDisp.activeIomfb.ambLux - 250.0) < 1e-3);
    assert(std::fabs(delDisp.activeIomfb.swapBrt - 195.0) < 1e-3);
    assert(nm_v2_committed_brt()[reinterpret_cast<uintptr_t>(&delDisp)].stagedMask == 0u);

    // =========================================================================
    // Suite 6: Early-boot BOOL=NO with untouched *err==nil + non-nil withBlock fallback
    // =========================================================================
    Mac27CaDisplay strictDisp(/*enableLegacy1Arg=*/false);
    strictDisp.requireNonNilBlock = true;
    install_v64_swizzles_on_deep_stack(strictDisp);
    clobber_stack_after_init();

    // Failing with BOOL=NO and *err left untouched (0/nil) MUST NOT falsely latch strictDisp!
    strictDisp.failWithIomfbNotReady = true;
    strictDisp.failWithoutWritingErr = true;
    clamp_one_ca_display(&strictDisp, true);
    assert(nm_v2_latched_displays().count(reinterpret_cast<uintptr_t>(&strictDisp)) == 0u);
    strictDisp.failWithIomfbNotReady = false;
    strictDisp.failWithoutWritingErr = false;

    // Next update before Swap #1 retries with noopBlk fallback when nil block returns NO -> latches cleanly!
    clamp_one_ca_display(&strictDisp, true);
    strictDisp.simulateDisplaySwap();
    assert(nm_v2_latched_displays().count(reinterpret_cast<uintptr_t>(&strictDisp)) == 1u);
    assert(strictDisp.swapCount == 1u && strictDisp.swapNanLines == 0u);
    assert(std::fabs(strictDisp.activeIomfb.ambLux - 100.0) < 1e-3);

    std::puts("PASS V64 Zero-Line commitBrightness:withBlock: / forceCommitBrightness:withBlock: 0-NaN boot & ALS transition suite");
    return 0;
}
