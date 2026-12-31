// SPDX-License-Identifier: BSD-2-Clause-Patent
// Compile-time & nm-symbol audit TU for all C++ headers + V64 NativeAdrenoMetalV2.mm
// function-local heap-allocated singletons, atomics, locks, and helpers:
// MUST emit 0 _GLOBAL__sub_I_* and 0 __cxa_atexit symbols under both Clang++ and GCC!
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "air_to_nir/le_codec.hpp"
#include "NativeMetalPsoCache.hpp"
#include "NativeMetalBinaryArchive.hpp"
#include "NativeMetalV2FFI.h"

namespace {

struct HostPodLock {
    uint32_t unfair;
    std::atomic<uintptr_t> owner;
    uint32_t depth;
};

struct NMV2UbwcAnchorState {
    uint32_t refCount = 0u;
    uint32_t activeCbRefs = 0u;
    uint32_t liveLinearWrapperCount = 0u;
    uint64_t linearUseEpoch = 0ULL;
    bool rawSlotExposed = false;
    bool promoting = false;
};

struct NMV2UbwcAuthEntry {
    uint32_t compId;
    uint64_t compGen;
};

static inline uint64_t nm_v2_alloc_ubwc_companion_gen(void) {
    static std::atomic<uint64_t> sNextUbwcGen{1ULL};
    return sNextUbwcGen.fetch_add(1ULL, std::memory_order_relaxed);
}

static inline HostPodLock &nm_v2_ws_ubwc_promote_lock(void) {
    static HostPodLock sLock{};
    return sLock;
}

static inline std::unordered_map<uint32_t, NMV2UbwcAnchorState> &nm_v2_ubwc_anchor_map(void) {
    static std::unordered_map<uint32_t, NMV2UbwcAnchorState> *m =
        new std::unordered_map<uint32_t, NMV2UbwcAnchorState>();
    return *m;
}

static inline HostPodLock &nm_v2_ubwc_tag_lock(void) {
    static HostPodLock sTagLock{};
    return sTagLock;
}

static inline std::unordered_map<uint32_t, NMV2UbwcAuthEntry> &nm_v2_ubwc_auth_map(void) {
    static std::unordered_map<uint32_t, NMV2UbwcAuthEntry> *m =
        new std::unordered_map<uint32_t, NMV2UbwcAuthEntry>();
    return *m;
}

} // namespace

extern "C" uint64_t nm_v64_zero_ctor_probe(const uint8_t *p, size_t n) {
    nm::le::Reader r{p, n, 0u};
    uint32_t v = 0u;
    (void)r.get_u32(v);
    auto &lk1 = nm_v2_ws_ubwc_promote_lock();
    auto &lk2 = nm_v2_ubwc_tag_lock();
    (void)lk1;
    (void)lk2;
    return nm_v2_alloc_ubwc_companion_gen() ^
           static_cast<uint64_t>(nm_v2_ubwc_anchor_map().size()) ^
           static_cast<uint64_t>(nm_v2_ubwc_auth_map().size()) ^
           static_cast<uint64_t>(v ^ nm::pso_cache::kFormatVersion ^ kNmbaFormatVersion) ^
           static_cast<uint64_t>(static_cast<uint32_t>(NM_V2_ERR_DISPLAY_CANCELLED));
}
