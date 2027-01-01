// SPDX-License-Identifier: BSD-2-Clause-Patent
// Verifies all V64 brightness file-scope atomics/thread-locals generate ZERO _GLOBAL__sub_I_* or __cxa_atexit.
#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

using IMP = void (*)(void);
static std::atomic<bool> gNmV2WsAnyDisplayLatched{false};
static std::atomic<IMP> gNmV2OrigCommitBrt1{nullptr};
static std::atomic<char> gNmV2OrigCommitBrt1Ret{0};
static std::atomic<char> gNmV2OrigCommitBrt1Arg2{0};
static std::atomic<IMP> gNmV2OrigCommitBrt0{nullptr};
static std::atomic<char> gNmV2OrigCommitBrt0Ret{0};
static std::atomic<IMP> gNmV2OrigCommitBrtWithBlk{nullptr};
static std::atomic<char> gNmV2OrigCommitBrtWithBlkRet{0};
static std::atomic<char> gNmV2OrigCommitBrtWithBlkArg2{0};
static std::atomic<IMP> gNmV2OrigForceCommitBrtWithBlk{nullptr};
static std::atomic<char> gNmV2OrigForceCommitBrtWithBlkRet{0};
static std::atomic<char> gNmV2OrigForceCommitBrtWithBlkArg2{0};
static std::atomic<IMP> gNmV2OrigForceCommitBrt1{nullptr};
static std::atomic<char> gNmV2OrigForceCommitBrt1Ret{0};
static std::atomic<char> gNmV2OrigForceCommitBrt1Arg2{0};
static std::atomic<IMP> gNmV2OrigForceCommitBrt0{nullptr};
static std::atomic<char> gNmV2OrigForceCommitBrt0Ret{0};
static thread_local uint32_t sNmV2InInternalRestage = 0u;
static thread_local uint32_t sNmV2InSwizzledCommit = 0u;

extern "C" uint32_t v64_als_probe_symbols(IMP fn) {
    gNmV2OrigCommitBrtWithBlk.store(fn, std::memory_order_release);
    gNmV2OrigForceCommitBrtWithBlk.store(fn, std::memory_order_release);
    gNmV2OrigForceCommitBrt1.store(fn, std::memory_order_release);
    gNmV2OrigForceCommitBrt0.store(fn, std::memory_order_release);
    gNmV2OrigCommitBrt1.store(fn, std::memory_order_release);
    gNmV2OrigCommitBrt0.store(fn, std::memory_order_release);
    gNmV2OrigCommitBrt1Ret.store('B', std::memory_order_relaxed);
    gNmV2OrigCommitBrt1Arg2.store('^', std::memory_order_relaxed);
    gNmV2OrigCommitBrt0Ret.store('B', std::memory_order_relaxed);
    gNmV2OrigCommitBrtWithBlkRet.store('B', std::memory_order_relaxed);
    gNmV2OrigCommitBrtWithBlkArg2.store('^', std::memory_order_relaxed);
    gNmV2OrigForceCommitBrtWithBlkRet.store('B', std::memory_order_relaxed);
    gNmV2OrigForceCommitBrtWithBlkArg2.store('^', std::memory_order_relaxed);
    gNmV2OrigForceCommitBrt1Ret.store('B', std::memory_order_relaxed);
    gNmV2OrigForceCommitBrt1Arg2.store('^', std::memory_order_relaxed);
    gNmV2OrigForceCommitBrt0Ret.store('B', std::memory_order_relaxed);
    gNmV2WsAnyDisplayLatched.store(true, std::memory_order_release);
    return sNmV2InInternalRestage + sNmV2InSwizzledCommit;
}
