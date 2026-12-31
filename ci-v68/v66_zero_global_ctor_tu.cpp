// SPDX-License-Identifier: BSD-2-Clause-Patent
// Verifies all V66 brightness file-scope atomics/tables/thread-locals generate ZERO _GLOBAL__sub_I_* or __cxa_atexit.
#include <atomic>
#include <cstdint>

using IMP = void (*)(void);
using Class = struct objc_class *;
static constexpr Class Nil = nullptr;

static std::atomic<double> gNmV2WsLastGoodNits{0.0};
static std::atomic<bool> gNmV2WsEdrLockActive{false};
static std::atomic<bool> gNmV2WsClampedFirstPresent{false};
static std::atomic<uint64_t> gNmV2WsUpdateBegan{0};
static std::atomic<uint64_t> gNmV2WsLastAsk{0};
static std::atomic<bool> gNmV2WsClampedFirstUpdate{false};
static std::atomic<bool> gNmV2WsAnyDisplayLatched{false};
static std::atomic<uint32_t> gNmV2WsHz{120u};
static std::atomic<bool> gNmV2WsFreeWakeActive{false};
static std::atomic<uint64_t> gNmV2WsNextCmdBufHealTick{0};
static std::atomic<uint64_t> gNmV2WsNextIoregSyncTick{0};

struct NmV2SavedGetterImp {
    std::atomic<IMP> imp{nullptr};
    std::atomic<char> retType{0};
};
static constexpr uint32_t kNmV2GetSlotCount = 16u;
static constexpr uint32_t kNmV2MaxSwizzledDisplayClasses = 32u;
static constexpr uint32_t kNmV2PrestageUlpCycle = 11u;
struct NmV2SwizzledDisplayClassEntry {
    std::atomic<uintptr_t> clsBits{0u};
    NmV2SavedGetterImp getters[kNmV2GetSlotCount];
};
static NmV2SwizzledDisplayClassEntry gNmV2SwizzledDisplayClasses[kNmV2MaxSwizzledDisplayClasses];
static std::atomic<uint32_t> gNmV2SwizzledDisplayClassCount{0u};

static thread_local uint32_t sNmV2InInternalRestage = 0u;
static thread_local uint32_t sNmV2InSwizzledCommit = 0u;
static thread_local uint32_t sNmV2InDisplayUpdateHook = 0u;
static thread_local uint32_t sNmV2InSelfHealCommit = 0u;
static thread_local uint32_t sNmV2InBeginExternalUpdate = 0u;

extern "C" uint32_t v66_als_probe_symbols(Class c, IMP fn) {
    (void)Nil;
    gNmV2SwizzledDisplayClasses[0].clsBits.store(reinterpret_cast<uintptr_t>(c), std::memory_order_release);
    gNmV2SwizzledDisplayClasses[0].getters[0].imp.store(fn, std::memory_order_release);
    gNmV2SwizzledDisplayClasses[0].getters[0].retType.store('f', std::memory_order_relaxed);
    gNmV2SwizzledDisplayClassCount.store(1u, std::memory_order_release);
    gNmV2WsHz.store(120u, std::memory_order_relaxed);
    gNmV2WsFreeWakeActive.store(true, std::memory_order_relaxed);
    gNmV2WsNextCmdBufHealTick.store(2000ULL, std::memory_order_relaxed);
    gNmV2WsNextIoregSyncTick.store(1ULL, std::memory_order_relaxed);
    gNmV2WsLastGoodNits.store(180.0, std::memory_order_relaxed);
    gNmV2WsEdrLockActive.store(true, std::memory_order_relaxed);
    gNmV2WsClampedFirstPresent.store(true, std::memory_order_relaxed);
    gNmV2WsUpdateBegan.store(1ULL, std::memory_order_relaxed);
    gNmV2WsLastAsk.store(1ULL, std::memory_order_relaxed);
    gNmV2WsClampedFirstUpdate.store(true, std::memory_order_relaxed);
    gNmV2WsAnyDisplayLatched.store(true, std::memory_order_release);
    return kNmV2PrestageUlpCycle + sNmV2InInternalRestage + sNmV2InSwizzledCommit +
           sNmV2InDisplayUpdateHook + sNmV2InSelfHealCommit + sNmV2InBeginExternalUpdate;
}
