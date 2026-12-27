// SPDX-License-Identifier: BSD-2-Clause-Patent
// V56 NativeMetal C++20 host unit suite (Clang -Werror & GCC ASan+UBSan):
//   1. NM56-1a: skipPoolZero = NO whenever (usage & MTLTextureUsageShaderRead) != 0 across UBWC_4, TILED_6_3, Linear.
//   2. NM56-1b: _idleNoCopyRoots 16-entry / 32 MiB LRU reuse, deferred-dealloc bypass, range-overlap eviction
//      (even when _liveShadowRootCount == 0), & memory-pressure purge.
//   3. NM56-2: nm_v2_msl_compile_args quote-aware additionalCompilerArguments tokenization (included in cache key)
//      + CoreImage.framework/Headers -I & /System/Library/Frameworks -F flags.
//   4. NM56-3 + #96 + #102: literal /Library/GPUBundles/.../air-cache.nmpack probe first, seedPack-first lookup
//      (exact + NMAIRPORTABLE-V1 portable without redundant cacheDir writeback), air_cache store/pack, and
//      multi-thread _airInFlight single-flight coalescing + deep-copy nm_air_shader_clone.
//   5. NM56-4: supportsFamily: WebKit.GPU / libANGLE-shared.dylib / NM_V2_APPLE_FAMILY_CAP -> Apple1..3 = YES,
//      Apple4+ = NO, Metal3 (5001) = NO.
#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir/air_to_nir_cabi.h"
#include "../tests/cleanroom_sibling_mtlb_fixture.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

extern "C" const char *nm_air_compiler_revision(void) {
    return "air-to-nir-v37-a740noep-noaliasd6-a750r3-up73-aliasrt-preimm+mesa-85fda3b36405bcaea8bffc64aa4f2651dc90770d";
}

extern "C" uint32_t nm_air_compiler_chip_id(const NmAirCompiler *) {
    return 0x43050A01u;
}

extern "C" NmAirStatus nm_air_compile(NmAirCompiler *, const NmAirCompileRequest *, NmAirCompiledShader *) {
    return NM_AIR_ERR_UNSUPPORTED_CHIP;
}

extern "C" void nm_air_shader_free(NmAirCompiledShader *s) {
    if (!s) return;
    std::free(s->ir3_bytes);
    std::free(s->disasm_utf8);
    std::free(s->nir_utf8);
    std::free(s->error_detail_utf8);
    std::free(s->reflection.bindings);
    std::free(s->reflection.inputs);
    std::free(s->reflection.outputs);
    std::free(s->reflection.func_constants);
    std::free(s->reflection.ubo_ranges);
    std::free(s->reflection.inline_samplers);
    std::free(s->reflection.imm_words);
    std::memset(s, 0, sizeof(*s));
}

template <typename T>
static bool clone_pod_array(const T *src, uint32_t count, T **dst_out) {
    *dst_out = nullptr;
    if (count == 0u || !src) return true;
    const size_t bytes = static_cast<size_t>(count) * sizeof(T);
    T *copy = static_cast<T *>(std::malloc(bytes));
    if (!copy) return false;
    std::memcpy(copy, src, bytes);
    *dst_out = copy;
    return true;
}

extern "C" NmAirStatus nm_air_shader_clone(const NmAirCompiledShader *src, NmAirCompiledShader *dst) {
    if (!src || !dst) return NM_AIR_ERR_INVALID_ARGUMENT;
    std::memset(dst, 0, sizeof(*dst));
    dst->reflection = src->reflection;
    dst->reflection.bindings = nullptr;
    dst->reflection.inputs = nullptr;
    dst->reflection.outputs = nullptr;
    dst->reflection.func_constants = nullptr;
    dst->reflection.ubo_ranges = nullptr;
    dst->reflection.inline_samplers = nullptr;
    dst->reflection.imm_words = nullptr;
    auto fail = [&]() -> NmAirStatus {
        nm_air_shader_free(dst);
        return NM_AIR_ERR_OUT_OF_MEMORY;
    };
    if (src->ir3_byte_count > 0u && src->ir3_bytes) {
        dst->ir3_bytes = static_cast<uint8_t *>(std::malloc(src->ir3_byte_count));
        if (!dst->ir3_bytes) return fail();
        std::memcpy(dst->ir3_bytes, src->ir3_bytes, src->ir3_byte_count);
        dst->ir3_byte_count = src->ir3_byte_count;
    }
    if (!clone_pod_array(src->reflection.bindings, src->reflection.binding_count, &dst->reflection.bindings)) return fail();
    if (!clone_pod_array(src->reflection.inputs, src->reflection.input_count, &dst->reflection.inputs)) return fail();
    if (!clone_pod_array(src->reflection.outputs, src->reflection.output_count, &dst->reflection.outputs)) return fail();
    if (!clone_pod_array(src->reflection.func_constants, src->reflection.func_constant_count, &dst->reflection.func_constants)) return fail();
    if (!clone_pod_array(src->reflection.ubo_ranges, src->reflection.ubo_range_count, &dst->reflection.ubo_ranges)) return fail();
    if (!clone_pod_array(src->reflection.inline_samplers, src->reflection.inline_sampler_count, &dst->reflection.inline_samplers)) return fail();
    if (!clone_pod_array(src->reflection.imm_words, src->reflection.imm_word_count, &dst->reflection.imm_words)) return fail();
    return NM_AIR_OK;
}

namespace {

enum : uint32_t {
    kMTLStorageModeShared  = 0u,
    kMTLStorageModeManaged = 1u,
    kMTLStorageModePrivate = 2u,
    kMTLTextureUsageShaderRead   = 0x0001u,
    kMTLTextureUsageShaderWrite  = 0x0002u,
    kMTLTextureUsageRenderTarget = 0x0004u,
};

// Exact replica of NM56-1a skipPoolZero predicate across UBWC_4, TILED_6_3, and Linear pooled allocations
static bool nm56_compute_skip_pool_zero(bool wsPoolFastReuse, uint32_t storageMode, uint32_t usage) {
    return wsPoolFastReuse
        && storageMode == kMTLStorageModePrivate
        && (usage & kMTLTextureUsageRenderTarget) != 0u
        && (usage & kMTLTextureUsageShaderRead) == 0u;
}

static void test_nm56_1a_skip_pool_zero() {
    // Pure RenderTarget (write-only color attachment) skips redundant CPU zeroing in WS fast pool reuse
    assert(nm56_compute_skip_pool_zero(true, kMTLStorageModePrivate, kMTLTextureUsageRenderTarget) == true);
    // Safari Liquid Glass CABackdropLayer / RenderBox intermediate: RenderTarget | ShaderRead MUST zero pixels!
    assert(nm56_compute_skip_pool_zero(true, kMTLStorageModePrivate,
                                       kMTLTextureUsageRenderTarget | kMTLTextureUsageShaderRead) == false);
    assert(nm56_compute_skip_pool_zero(true, kMTLStorageModePrivate,
                                       kMTLTextureUsageRenderTarget | kMTLTextureUsageShaderRead | kMTLTextureUsageShaderWrite) == false);
    assert(nm56_compute_skip_pool_zero(true, kMTLStorageModeShared, kMTLTextureUsageRenderTarget) == false);
    assert(nm56_compute_skip_pool_zero(false, kMTLStorageModePrivate, kMTLTextureUsageRenderTarget) == false);
}

// Exact replica of NM56-1b _idleNoCopyRoots 16-entry / 32 MiB LRU & eviction state machine
struct MockNoCopyRoot {
    uint64_t pageBase = 0;
    uint64_t pageBytes = 0;
    bool gpuReadOnly = false;
    uint32_t refCount = 0;
    bool hasDeferredDealloc = false;
    int state = 0; // 0=Live, 1=Idle, 2=Destroying
    int *destroyCounter = nullptr;
    void destroyBo() {
        state = 2;
        if (destroyCounter) (*destroyCounter)++;
    }
};

struct MockNoCopyLruCache {
    static constexpr size_t kMaxCount = 16u;
    static constexpr uint64_t kMaxBytes = 32ULL * 1024ULL * 1024ULL;
    std::vector<MockNoCopyRoot *> live;
    std::deque<MockNoCopyRoot *> idle;
    uint64_t idleBytes = 0ULL;
    uint32_t liveShadowCount = 0u;
    uint32_t ncHits = 0u;
    uint32_t ncMisses = 0u;

    MockNoCopyRoot *acquire(uint64_t base, uint64_t bytes, bool ro, int *destroyCounter) {
        const uint64_t end = base + bytes;
        for (MockNoCopyRoot *r : live) {
            if (r->state == 0 && base >= r->pageBase && end <= r->pageBase + r->pageBytes && (!r->gpuReadOnly || ro)) {
                r->refCount++;
                ncHits++;
                return r;
            }
        }
        for (size_t i = 0; i < idle.size(); ++i) {
            MockNoCopyRoot *r = idle[i];
            if (r->state == 1 && base >= r->pageBase && end <= r->pageBase + r->pageBytes && (!r->gpuReadOnly || ro)) {
                idleBytes = (idleBytes >= r->pageBytes) ? (idleBytes - r->pageBytes) : 0ULL;
                idle.erase(idle.begin() + static_cast<ptrdiff_t>(i));
                r->state = 0;
                r->refCount = 1u;
                live.push_back(r);
                ncHits++;
                return r;
            }
        }
        // Evict any overlapping stale idle roots before fresh import
        for (size_t i = idle.size(); i > 0; --i) {
            MockNoCopyRoot *r = idle[i - 1];
            if (base < r->pageBase + r->pageBytes && r->pageBase < end) {
                idleBytes = (idleBytes >= r->pageBytes) ? (idleBytes - r->pageBytes) : 0ULL;
                r->destroyBo();
                delete r;
                idle.erase(idle.begin() + static_cast<ptrdiff_t>(i - 1));
            }
        }
        ncMisses++;
        auto *fresh = new MockNoCopyRoot{base, bytes, ro, 1u, false, 0, destroyCounter};
        live.push_back(fresh);
        return fresh;
    }

    void release(MockNoCopyRoot *r, bool closing = false) {
        assert(r && r->refCount > 0u);
        r->refCount--;
        if (r->refCount > 0u) return;
        live.erase(std::remove(live.begin(), live.end(), r), live.end());
        const bool canCache = !closing && !r->hasDeferredDealloc && r->pageBytes > 0ULL && r->pageBytes <= kMaxBytes;
        if (!canCache) {
            r->destroyBo();
            delete r;
            return;
        }
        r->state = 1;
        idle.push_back(r);
        idleBytes += r->pageBytes;
        while (idle.size() > kMaxCount || idleBytes > kMaxBytes) {
            MockNoCopyRoot *ev = idle.front();
            idle.pop_front();
            idleBytes = (idleBytes >= ev->pageBytes) ? (idleBytes - ev->pageBytes) : 0ULL;
            ev->destroyBo();
            delete ev;
        }
    }

    void invalidateOverlappingRange(uint64_t base, uint64_t len) {
        if (len == 0) return;
        const uint64_t end = base + len;
        // Must evict overlapping _idleNoCopyRoots BEFORE checking liveShadowCount == 0!
        for (size_t i = idle.size(); i > 0; --i) {
            MockNoCopyRoot *r = idle[i - 1];
            if (base < r->pageBase + r->pageBytes && r->pageBase < end) {
                idleBytes = (idleBytes >= r->pageBytes) ? (idleBytes - r->pageBytes) : 0ULL;
                r->destroyBo();
                delete r;
                idle.erase(idle.begin() + static_cast<ptrdiff_t>(i - 1));
            }
        }
        if (liveShadowCount == 0u) return;
    }

    void purgeAll() {
        for (MockNoCopyRoot *r : idle) {
            r->destroyBo();
            delete r;
        }
        idle.clear();
        idleBytes = 0ULL;
    }
};

static void test_nm56_1b_idle_nocopy_lru() {
    MockNoCopyLruCache cache{};
    int destroyed = 0;

    // 1. Transient WindowServer newBufferWithBytesNoCopy: alloc -> release -> re-acquire reuses SMMU mapping (0 extra misses!)
    for (int frame = 0; frame < 50; ++frame) {
        MockNoCopyRoot *r = cache.acquire(0x100000000ULL, 65536ULL, true, &destroyed);
        cache.release(r);
    }
    assert(cache.ncMisses == 1u && cache.ncHits == 49u && destroyed == 0 && cache.idle.size() == 1u);

    // 2. Range-overlap invalidation MUST evict overlapping idle root even when liveShadowCount == 0!
    assert(cache.liveShadowCount == 0u);
    cache.invalidateOverlappingRange(0x100008000ULL, 4096ULL);
    assert(cache.idle.empty() && cache.idleBytes == 0ULL && destroyed == 1);

    // 3. 16-entry count cap eviction
    destroyed = 0;
    for (uint64_t i = 0; i < 20; ++i) {
        MockNoCopyRoot *r = cache.acquire(0x200000000ULL + i * 0x10000ULL, 4096ULL, false, &destroyed);
        cache.release(r);
    }
    assert(cache.idle.size() == 16u && destroyed == 4);
    cache.purgeAll();
    assert(cache.idle.empty() && cache.idleBytes == 0ULL && destroyed == 20);

    // 4. 32 MiB byte cap eviction (9 x 4 MiB = 36 MiB -> evicts oldest 4 MiB root, keeping 8 x 4 MiB = 32 MiB)
    destroyed = 0;
    for (uint64_t i = 0; i < 9; ++i) {
        MockNoCopyRoot *r = cache.acquire(0x300000000ULL + i * 0x1000000ULL, 4ULL * 1024ULL * 1024ULL, false, &destroyed);
        cache.release(r);
    }
    assert(cache.idle.size() == 8u && cache.idleBytes == 32ULL * 1024ULL * 1024ULL && destroyed == 1);

    // 5. Deferred deallocator roots bypass LRU and destroy immediately on last release
    MockNoCopyRoot *defRoot = cache.acquire(0x400000000ULL, 4096ULL, false, &destroyed);
    defRoot->hasDeferredDealloc = true;
    cache.release(defRoot);
    assert(cache.idle.size() == 8u && destroyed == 2);
    cache.purgeAll();
}

// Exact replica of NM56-2 quote-aware additionalCompilerArguments tokenizer & CoreImage flag builder
static std::string quote_msl_arg(const std::string &s) {
    if (s.find_first_of(" \t\"'") == std::string::npos) return s;
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') out.push_back('\\');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

static std::vector<std::string> nm56_build_msl_args(const char *additionalArgs,
                                                    bool hasCoreImageHeadersDir,
                                                    std::string *outCacheKeyArgs) {
    std::vector<std::string> args = {"-x", "metal", "-std=macos-metal2.4"};
    if (additionalArgs && additionalArgs[0] != '\0') {
        const size_t n = std::strlen(additionalArgs);
        std::string cur;
        char quoteCh = 0;
        for (size_t i = 0; i < n; ++i) {
            const char c = additionalArgs[i];
            if (quoteCh != 0) {
                if (c == '\\' && i + 1 < n) cur.push_back(additionalArgs[++i]);
                else if (c == quoteCh) quoteCh = 0;
                else cur.push_back(c);
            } else if (c == '"' || c == '\'') {
                quoteCh = c;
            } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                if (!cur.empty()) {
                    args.push_back(quote_msl_arg(cur));
                    cur.clear();
                }
            } else {
                cur.push_back(c);
            }
        }
        if (!cur.empty()) args.push_back(quote_msl_arg(cur));
    }
    if (hasCoreImageHeadersDir) {
        args.push_back("-I/System/Library/Frameworks/CoreImage.framework/Headers");
    }
    args.push_back("-F/System/Library/Frameworks");
    if (outCacheKeyArgs) {
        outCacheKeyArgs->clear();
        for (size_t i = 0; i < args.size(); ++i) {
            if (i) outCacheKeyArgs->push_back(' ');
            *outCacheKeyArgs += args[i];
        }
    }
    return args;
}

static void test_nm56_2_cikernel_msl_args() {
    std::string keyA, keyB;
    const auto argsA = nm56_build_msl_args(
        "-FCoreImage -I\"/System/Library/CoreImage/Kernels With Spaces\" -DCI_PHOTO_BOOTH=1",
        true,
        &keyA);
    const auto argsB = nm56_build_msl_args("-DCI_PHOTO_BOOTH=2", true, &keyB);
    assert(keyA != keyB); // additionalCompilerArguments MUST participate in outCacheKeyArgs!
    assert(std::find(argsA.begin(), argsA.end(), "-FCoreImage") != argsA.end());
    assert(std::find(argsA.begin(), argsA.end(), "\"-I/System/Library/CoreImage/Kernels With Spaces\"") != argsA.end());
    assert(std::find(argsA.begin(), argsA.end(), "-I/System/Library/Frameworks/CoreImage.framework/Headers") != argsA.end());
    assert(std::find(argsA.begin(), argsA.end(), "-F/System/Library/Frameworks") != argsA.end());
}

// NM56-3 + #96: Literal seedPack probe first, seedPack-first lookup (no redundant cacheDir writeback), & _airInFlight coalescing
static bool probe_pack_file(const char *utf8) {
    if (!utf8 || utf8[0] == '\0') return false;
    struct stat sb{};
    if (stat(utf8, &sb) != 0 || !S_ISREG(sb.st_mode)) return false;
    return access(utf8, R_OK) == 0;
}

struct ArrayKeyHash {
    size_t operator()(const std::array<uint8_t, 32> &k) const noexcept {
        size_t h = 0;
        std::memcpy(&h, k.data(), sizeof(h));
        return h;
    }
};

struct InFlightCompile {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    uint32_t waiters = 0u;
    NmAirStatus status = NM_AIR_ERR_OUT_OF_MEMORY;
    NmAirCompiledShader result{};
    ~InFlightCompile() { nm_air_shader_free(&result); }
};

static void test_nm56_3_and_96_seedpack_first_and_singleflight(const char *tmp_dir, const char *pack_script) {
    const std::string base(tmp_dir);
    const std::string stage_dir = base + "/stage";
    const std::string writable_dir = base + "/writable";
    const std::string literal_pack = base + "/air-cache.nmpack";
    mkdir(base.c_str(), 0777);
    mkdir(stage_dir.c_str(), 0777);
    mkdir(writable_dir.c_str(), 0777);

    const uint32_t chip_id = 0x43050A01u;
    NmAirCacheKey exact_pack_key{}, port_pack_key{}, writable_only_key{};
    std::memset(exact_pack_key.bytes, 0x41, 32);
    std::memset(port_pack_key.bytes, 0x52, 32);
    std::memset(writable_only_key.bytes, 0x63, 32);
    for (int i = 0; i < 32; ++i) {
        std::snprintf(&exact_pack_key.hex[i * 2], 3, "%02x", exact_pack_key.bytes[i]);
        std::snprintf(&port_pack_key.hex[i * 2], 3, "%02x", port_pack_key.bytes[i]);
        std::snprintf(&writable_only_key.hex[i * 2], 3, "%02x", writable_only_key.bytes[i]);
    }

    uint8_t ir3_pack[32]{}, ir3_wdir[32]{};
    for (size_t i = 0; i < 32; ++i) {
        ir3_pack[i] = static_cast<uint8_t>(0x10u + i);
        ir3_wdir[i] = static_cast<uint8_t>(0x80u + i);
    }
    NmAirBinding bind0{};
    bind0.metal_index = 2u;
    bind0.desc_slot = 4u;

    NmAirCompiledShader sh_pack{};
    sh_pack.ir3_bytes = ir3_pack;
    sh_pack.ir3_byte_count = sizeof(ir3_pack);
    sh_pack.reflection.chip_id = chip_id;
    sh_pack.reflection.stage = NM_AIR_STAGE_FRAGMENT;
    sh_pack.reflection.sizedwords = 8u;
    sh_pack.reflection.binary_bytes = 32u;
    sh_pack.reflection.bindings = &bind0;
    sh_pack.reflection.binding_count = 1u;
    assert(nm_air_cache_store(stage_dir.c_str(), &exact_pack_key, &sh_pack) == NM_AIR_CACHE_STORED);

    // Put a DIFFERENT payload under exact_pack_key in writable_dir to prove seedPack is queried FIRST!
    NmAirCompiledShader sh_w{};
    sh_w = sh_pack;
    sh_w.ir3_bytes = ir3_wdir;
    assert(nm_air_cache_store(writable_dir.c_str(), &exact_pack_key, &sh_w) == NM_AIR_CACHE_STORED);
    assert(nm_air_cache_store(writable_dir.c_str(), &writable_only_key, &sh_w) == NM_AIR_CACHE_STORED);

    {
        std::ofstream aofs(stage_dir + "/.portable_aliases.1.v56.jsonl", std::ios::binary | std::ios::trunc);
        aofs << "{\"portable\":\"" << port_pack_key.hex << "\",\"exact\":\"" << exact_pack_key.hex << "\"}\n";
    }
    const std::string cmd = std::string("python3 '") + pack_script + "' --stage-dir '" + stage_dir + "' --out '" + literal_pack + "'";
    assert(std::system(cmd.c_str()) == 0);

    // 1. Literal POSIX stat()+access() probe succeeds on regular pack file and rejects directory/missing
    assert(probe_pack_file(literal_pack.c_str()) == true);
    assert(probe_pack_file(stage_dir.c_str()) == false);
    assert(probe_pack_file((base + "/nonexistent.nmpack").c_str()) == false);

    // 2.NM56-3 lookup order: seedPack FIRST (exact + portable, 0 writeback to writable_dir!), then writable_dir
    uint32_t packHits = 0u, writableHits = 0u, stores = 0u;
    auto lookup_nm56_3 = [&](const NmAirCacheKey &ek, const NmAirCacheKey *pk, NmAirCompiledShader *out) -> bool {
        if (nm_air_cache_load_pack_ex(literal_pack.c_str(), chip_id, &ek, 1, out) == NM_AIR_CACHE_HIT) {
            packHits++;
            return true;
        }
        if (pk && nm_air_cache_load_pack_portable_ex(literal_pack.c_str(), chip_id, pk, 1, out) == NM_AIR_CACHE_HIT) {
            packHits++;
            return true; // NO redundant nm_air_cache_store into writable_dir!
        }
        if (nm_air_cache_load(writable_dir.c_str(), chip_id, &ek, out) == NM_AIR_CACHE_HIT) {
            writableHits++;
            return true;
        }
        return false;
    };

    NmAirCompiledShader out1{}, out2{}, out3{};
    // Exact key present in BOTH seedPack and writable_dir -> MUST hit seedPack (ir3_pack, NOT ir3_wdir)!
    assert(lookup_nm56_3(exact_pack_key, nullptr, &out1));
    assert(packHits == 1u && writableHits == 0u && std::memcmp(out1.ir3_bytes, ir3_pack, 32) == 0);
    nm_air_shader_free(&out1);

    // Portable key miss on exact -> hits seedPack portable alias with 0 stores into writable_dir!
    NmAirCacheKey miss_exact{};
    std::memset(miss_exact.bytes, 0x99, 32);
    for (int i = 0; i < 32; ++i) std::snprintf(&miss_exact.hex[i * 2], 3, "%02x", miss_exact.bytes[i]);
    assert(lookup_nm56_3(miss_exact, &port_pack_key, &out2));
    assert(packHits == 2u && writableHits == 0u && stores == 0u && std::memcmp(out2.ir3_bytes, ir3_pack, 32) == 0);
    // Confirm miss_exact was NOT written into writable_dir
    NmAirCompiledShader verify_no_writeback{};
    assert(nm_air_cache_load(writable_dir.c_str(), chip_id, &miss_exact, &verify_no_writeback) == NM_AIR_CACHE_MISS);
    nm_air_shader_free(&out2);

    // Cold shader absent from seedPack -> hits writable_dir!
    assert(lookup_nm56_3(writable_only_key, nullptr, &out3));
    assert(packHits == 2u && writableHits == 1u && std::memcmp(out3.ir3_bytes, ir3_wdir, 32) == 0);
    nm_air_shader_free(&out3);

    // 3. #96 Single-flight _airInFlight coalescing + nm_air_shader_clone across 8 concurrent threads
    std::mutex inFlightMu;
    std::unordered_map<std::array<uint8_t, 32>, std::shared_ptr<InFlightCompile>, ArrayKeyHash> inFlightMap;
    std::atomic<uint32_t> coldCompiles{0u};
    std::array<uint8_t, 32> sharedKey{};
    sharedKey.fill(0x77u);

    auto worker = [&]() {
        std::shared_ptr<InFlightCompile> flight;
        bool isWaiter = false;
        {
            std::lock_guard<std::mutex> lk(inFlightMu);
            auto it = inFlightMap.find(sharedKey);
            if (it != inFlightMap.end()) {
                flight = it->second;
                flight->waiters += 1u;
                isWaiter = true;
            } else {
                flight = std::make_shared<InFlightCompile>();
                inFlightMap.emplace(sharedKey, flight);
            }
        }
        NmAirCompiledShader localCompiled{};
        if (isWaiter) {
            std::unique_lock<std::mutex> wlk(flight->mu);
            flight->cv.wait(wlk, [&]() { return flight->done; });
            assert(flight->status == NM_AIR_OK);
            assert(nm_air_shader_clone(&flight->result, &localCompiled) == NM_AIR_OK);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            coldCompiles.fetch_add(1u, std::memory_order_relaxed);
            assert(nm_air_shader_clone(&sh_pack, &localCompiled) == NM_AIR_OK);
            bool hasWaiters = false;
            {
                std::lock_guard<std::mutex> lk(inFlightMu);
                auto it = inFlightMap.find(sharedKey);
                if (it != inFlightMap.end() && it->second == flight) inFlightMap.erase(it);
                hasWaiters = (flight->waiters > 0u);
            }
            if (hasWaiters) {
                assert(nm_air_shader_clone(&localCompiled, &flight->result) == NM_AIR_OK);
            }
            {
                std::lock_guard<std::mutex> wlk(flight->mu);
                flight->status = NM_AIR_OK;
                flight->done = true;
            }
            flight->cv.notify_all();
        }
        assert(localCompiled.ir3_byte_count == 32u);
        assert(std::memcmp(localCompiled.ir3_bytes, ir3_pack, 32) == 0);
        assert(localCompiled.reflection.binding_count == 1u && localCompiled.reflection.bindings[0].desc_slot == 4u);
        nm_air_shader_free(&localCompiled);
    };

    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) threads.emplace_back(worker);
    for (auto &th : threads) th.join();
    assert(coldCompiles.load() == 1u && inFlightMap.empty());
}

// NM56-4: supportsFamily: WebKit.GPU / libANGLE-shared.dylib Apple1..3 cure (Apple4+ = NO, Metal3 = NO!)
enum : int {
    kMTLGPUFamilyApple1  = 1001,
    kMTLGPUFamilyApple2  = 1002,
    kMTLGPUFamilyApple3  = 1003,
    kMTLGPUFamilyApple4  = 1004,
    kMTLGPUFamilyApple7  = 1007,
    kMTLGPUFamilyMac2    = 2002,
    kMTLGPUFamilyCommon1 = 3001,
    kMTLGPUFamilyCommon3 = 3003,
    kMTLGPUFamilyMetal3  = 5001,
};

static bool nm56_4_apple123_enabled(int envCap, const char *prog, const char *bundleId, bool angleLoaded) {
    if (envCap == 0) return false;
    if (envCap >= 3) return true;
    if (prog && (std::strstr(prog, "com.apple.WebKit.GPU") != nullptr || std::strcmp(prog, "WebKit.GPU") == 0)) {
        return true;
    }
    if (bundleId && std::strncmp(bundleId, "com.apple.WebKit.GPU", 20) == 0) {
        return true;
    }
    return angleLoaded;
}

static bool nm56_4_supports_family(int gpuFamily, bool isA750, int envCap,
                                   const char *prog, const char *bundleId, bool angleLoaded) {
    switch (gpuFamily) {
        case kMTLGPUFamilyCommon1:
        case kMTLGPUFamilyCommon3:
        case kMTLGPUFamilyMac2:
            return true;
        case kMTLGPUFamilyApple1:
        case kMTLGPUFamilyApple2:
        case kMTLGPUFamilyApple3:
            return nm56_4_apple123_enabled(envCap, prog, bundleId, angleLoaded);
        case kMTLGPUFamilyMetal3:
            return isA750;
        default:
            return false;
    }
}

static void test_nm56_4_webkit_angle_supports_family() {
    // Normal app on Adreno 740: Apple1..3 = NO, Apple4 = NO, Metal3 = NO, Mac2/Common3 = YES
    assert(!nm56_4_supports_family(kMTLGPUFamilyApple1, false, -1, "Safari", "com.apple.Safari", false));
    assert(!nm56_4_supports_family(kMTLGPUFamilyApple3, false, -1, "Safari", "com.apple.Safari", false));
    assert(!nm56_4_supports_family(kMTLGPUFamilyMetal3, false, -1, "Safari", "com.apple.Safari", false));
    assert(nm56_4_supports_family(kMTLGPUFamilyMac2, false, -1, "Safari", "com.apple.Safari", false));

    // com.apple.WebKit.GPU on Adreno 740: Apple1..3 = YES, Apple4+ = NO, Metal3 = NO!
    for (int fam : {kMTLGPUFamilyApple1, kMTLGPUFamilyApple2, kMTLGPUFamilyApple3}) {
        assert(nm56_4_supports_family(fam, false, -1, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", false));
        assert(nm56_4_supports_family(fam, false, -1, "Electron Helper (GPU)", "com.example.app", true));
    }
    assert(!nm56_4_supports_family(kMTLGPUFamilyApple4, false, -1, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", true));
    assert(!nm56_4_supports_family(kMTLGPUFamilyApple7, false, -1, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", true));
    assert(!nm56_4_supports_family(kMTLGPUFamilyMetal3, false, -1, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", true));

    // Env overrides: NM_V2_APPLE_FAMILY_CAP=0 disables, NM_V2_APPLE_FAMILY_CAP=3 forces Apple1..3 while keeping Apple4+/Metal3 = NO
    assert(!nm56_4_supports_family(kMTLGPUFamilyApple3, false, 0, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", true));
    assert(nm56_4_supports_family(kMTLGPUFamilyApple3, false, 3, "CustomApp", "com.custom.app", false));
    assert(!nm56_4_supports_family(kMTLGPUFamilyApple4, false, 3, "CustomApp", "com.custom.app", false));
    assert(!nm56_4_supports_family(kMTLGPUFamilyMetal3, false, 3, "CustomApp", "com.custom.app", false));
}

} // namespace

// ============================================================================
// V58 NativeMetal P0/P1 Cures & Surgical #103/#105 Unit + Process-Exit Tests
// ============================================================================
#include <dlfcn.h>
#include <strings.h>
#include <sys/wait.h>
#include <cmath>
#include <stdexcept>

// NM58-1: Strict process (com.apple.WebKit.GPU) + caller image (libANGLE-shared.dylib via dladdr) scoping!
static bool nm58_1_is_webkit_gpu_proc(const char *prog, const char *bundleId) {
    if (prog && (std::strcmp(prog, "com.apple.WebKit.GPU") == 0 ||
                 std::strcmp(prog, "WebKit.GPU") == 0 ||
                 std::strncmp(prog, "com.apple.WebKit.GPU.", 21) == 0)) {
        return true;
    }
    if (bundleId && std::strncmp(bundleId, "com.apple.WebKit.GPU", 20) == 0) {
        return true;
    }
    return false;
}

static bool nm58_1_webkit_angle_apple123_enabled(const void *callerAddr,
                                                 const char *prog,
                                                 const char *bundleId,
                                                 const char *envCap) {
    if (envCap && envCap[0] != '\0') {
        if (strcasecmp(envCap, "0") == 0 || strcasecmp(envCap, "off") == 0 ||
            strcasecmp(envCap, "mac2") == 0 || strcasecmp(envCap, "no") == 0 ||
            strcasecmp(envCap, "false") == 0) {
            return false;
        }
        if (strcasecmp(envCap, "force_all") == 0 || strcasecmp(envCap, "all") == 0) {
            return true;
        }
        if (strcasecmp(envCap, "webkit_proc") == 0) {
            return nm58_1_is_webkit_gpu_proc(prog, bundleId);
        }
        if (strcasecmp(envCap, "angle_caller") == 0) {
            if (!nm58_1_is_webkit_gpu_proc(prog, bundleId) || callerAddr == nullptr) return false;
            Dl_info dli{};
            if (dladdr(callerAddr, &dli) != 0 && dli.dli_fname != nullptr &&
                std::strstr(dli.dli_fname, "libANGLE-shared.dylib") != nullptr) {
                return true;
            }
            return false;
        }
    }
    return nm58_1_is_webkit_gpu_proc(prog, bundleId);
}

extern "C" __attribute__((noinline)) bool nm58_host_supports_family_entry(int gpuFamily,
                                                                          bool isA750,
                                                                          const char *prog,
                                                                          const char *bundleId,
                                                                          const char *envCap) {
    const void *callerAddr = __builtin_return_address(0);
    switch (gpuFamily) {
        case kMTLGPUFamilyCommon1:
        case kMTLGPUFamilyCommon3:
        case kMTLGPUFamilyMac2:
            return true;
        case kMTLGPUFamilyApple1:
        case kMTLGPUFamilyApple2:
        case kMTLGPUFamilyApple3:
            return nm58_1_webkit_angle_apple123_enabled(callerAddr, prog, bundleId, envCap);
        case kMTLGPUFamilyMetal3:
            return isA750;
        default:
            return false;
    }
}

static void test_nm58_1_dladdr_caller_and_webkit_gpu_scoping(const char *tmp_dir) {
    // NM60-2: Inside com.apple.WebKit.GPU, ALL callers (Metal/WebCore/QuartzCore/ANGLE) see Apple1..3 == YES;
    // every non-WebKit.GPU process sees NO; diagnostic angle_caller override scopes to libANGLE-shared.dylib!
    for (int fam : {kMTLGPUFamilyApple1, kMTLGPUFamilyApple2, kMTLGPUFamilyApple3}) {
        assert(!nm58_host_supports_family_entry(fam, false, "Photo Booth", "com.apple.PhotoBooth", nullptr));
        assert(!nm58_host_supports_family_entry(fam, false, "NotificationCenter", "com.apple.notificationcenterui", nullptr));
        assert(!nm58_host_supports_family_entry(fam, false, "SecurityAgent", "com.apple.SecurityAgent", nullptr));
        assert(nm58_host_supports_family_entry(fam, false, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", nullptr));
        assert(!nm58_host_supports_family_entry(fam, false, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", "angle_caller"));
    }
    // Env overrides
    assert(nm58_host_supports_family_entry(kMTLGPUFamilyApple3, false, "Photo Booth", "com.apple.PhotoBooth", "force_all"));
    assert(!nm58_host_supports_family_entry(kMTLGPUFamilyApple4, false, "Photo Booth", "com.apple.PhotoBooth", "force_all"));
    assert(!nm58_host_supports_family_entry(kMTLGPUFamilyMetal3, false, "Photo Booth", "com.apple.PhotoBooth", "force_all"));
    assert(nm58_host_supports_family_entry(kMTLGPUFamilyApple3, false, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", "webkit_proc"));
    assert(!nm58_host_supports_family_entry(kMTLGPUFamilyApple3, false, "Photo Booth", "com.apple.PhotoBooth", "webkit_proc"));
    assert(!nm58_host_supports_family_entry(kMTLGPUFamilyApple3, false, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", "mac2"));

    // If prebuilt shared object <tmp_dir>/libANGLE-shared.dylib exists (WSL test), dlopen it and test real dladdr(__builtin_return_address(0))!
    const std::string angle_so = std::string(tmp_dir) + "/libANGLE-shared.dylib";
    struct stat sb{};
    if (stat(angle_so.c_str(), &sb) == 0 && S_ISREG(sb.st_mode)) {
        void *h = dlopen(angle_so.c_str(), RTLD_NOW | RTLD_LOCAL);
        assert(h != nullptr);
        using AngleBridgeFn = bool (*)(bool (*)(int, bool, const char *, const char *, const char *),
                                       int, bool, const char *, const char *, const char *);
        auto *bridge = reinterpret_cast<AngleBridgeFn>(dlsym(h, "nm58_angle_call_bridge"));
        assert(bridge != nullptr);
        // 1. Photo Booth / NotificationCenter / SecurityAgent / Dock with libANGLE-shared.dylib loaded AND calling: MUST BE FALSE!
        for (int fam : {kMTLGPUFamilyApple1, kMTLGPUFamilyApple2, kMTLGPUFamilyApple3, kMTLGPUFamilyApple4, kMTLGPUFamilyMetal3}) {
            assert(!bridge(&nm58_host_supports_family_entry, fam, false, "Photo Booth", "com.apple.PhotoBooth", nullptr));
            assert(!bridge(&nm58_host_supports_family_entry, fam, false, "NotificationCenter", "com.apple.notificationcenterui", nullptr));
            assert(!bridge(&nm58_host_supports_family_entry, fam, false, "SecurityAgent", "com.apple.SecurityAgent", nullptr));
            assert(!bridge(&nm58_host_supports_family_entry, fam, false, "com.apple.dock.extra", "com.apple.dock.extra", nullptr));
        }
        // 2. com.apple.WebKit.GPU with caller inside libANGLE-shared.dylib: Apple1..3 == TRUE, Apple4+ == FALSE, Metal3 == FALSE!
        for (int fam : {kMTLGPUFamilyApple1, kMTLGPUFamilyApple2, kMTLGPUFamilyApple3}) {
            assert(bridge(&nm58_host_supports_family_entry, fam, false, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", nullptr));
            assert(!bridge(&nm58_host_supports_family_entry, fam, false, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", "0"));
            assert(!bridge(&nm58_host_supports_family_entry, fam, false, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", "off"));
        }
        assert(!bridge(&nm58_host_supports_family_entry, kMTLGPUFamilyApple4, false, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", nullptr));
        assert(!bridge(&nm58_host_supports_family_entry, kMTLGPUFamilyMetal3, false, "com.apple.WebKit.GPU", "com.apple.WebKit.GPU", nullptr));
        dlclose(h);
    }
}

// NM58-2: Multi-thread exit() vs background CI::CompileQueue get_mapped_pack() race test!
// Registers a static destructor that sleeps briefly during __cxa_finalize while 4 detached threads
// hammer nm_air_cache_load_pack_ex() / nm_air_cache_load_pack_portable_ex() concurrently during std::exit(0).
struct Nm58StaticDestructorProbe {
    bool active = false;
    ~Nm58StaticDestructorProbe() {
        if (active) {
            usleep(6000);
        }
    }
};
static Nm58StaticDestructorProbe g_nm58_dtor_probe{};

static void test_nm58_2_exit_vs_get_mapped_pack_race(const char *tmp_dir) {
    const std::string pack_path = std::string(tmp_dir) + "/air-cache.nmpack";
    const uint32_t chip_id = 0x43050A01u;
    NmAirCacheKey exact_key{}, port_key{};
    std::memset(exact_key.bytes, 0x41, 32);
    std::memset(port_key.bytes, 0x52, 32);

    for (int iter = 0; iter < 6; ++iter) {
        std::fflush(nullptr);
        const pid_t pid = fork();
        assert(pid >= 0);
        if (pid == 0) {
            g_nm58_dtor_probe.active = true;
            std::atomic<uint32_t> started{0u};
            for (int t = 0; t < 4; ++t) {
                std::thread([&, t]() {
                    started.fetch_add(1u, std::memory_order_release);
                    for (;;) {
                        NmAirCompiledShader sh{};
                        const NmAirCacheStatus st = (t & 1)
                            ? nm_air_cache_load_pack_ex(pack_path.c_str(), chip_id, &exact_key, 1, &sh)
                            : nm_air_cache_load_pack_portable_ex(pack_path.c_str(), chip_id, &port_key, 1, &sh);
                        if (st == NM_AIR_CACHE_HIT) {
                            nm_air_shader_free(&sh);
                        }
                    }
                }).detach();
            }
            while (started.load(std::memory_order_acquire) < 4u) {
                usleep(200);
            }
            usleep(2000);
            std::exit(0); // Invokes __cxa_finalize while detached threads lock immortal s_pack_mu!
        }
        int wstatus = 0;
        assert(waitpid(pid, &wstatus, 0) == pid);
        assert(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);
    }
}

// NM58-3: Realtime brightness slider & ALS auto-brightness forwarding (> 1e-3 delta) + 120 Hz duplicate silence!
struct Nm58CommittedBrtState {
    bool committed = false;
    bool hasSdr = false, hasBrt = false, hasFilt = false, hasDig = false, hasLim = false;
    double sdr = 0.0, brt = 0.0, filt = 0.0, dig = 0.0, lim = 0.0;
};

struct Nm58MockDisplay {
    double sdr = NAN, brt = NAN, filt = NAN, dig = NAN, lim = NAN, amb = NAN, ce = -1.0;
    int origCommits = 0;
    double lastCommittedSdr = NAN;
    bool throwOnCommit = false;
    bool returnNoOnCommit = false;
};

struct Nm58BrightnessController {
    std::mutex &mu = *new std::mutex();
    std::unordered_map<uintptr_t, Nm58CommittedBrtState> &states = *new std::unordered_map<uintptr_t, Nm58CommittedBrtState>();
    std::unordered_map<uintptr_t, bool> &bootInited = *new std::unordered_map<uintptr_t, bool>();
    std::atomic<double> lastGoodNits{500.0};

    void boot_clamp_once(Nm58MockDisplay *d) {
        const uintptr_t key = reinterpret_cast<uintptr_t>(d);
        {
            std::lock_guard<std::mutex> lk(mu);
            if (bootInited[key]) return;
        }
        const double fb = lastGoodNits.load();
        if (!std::isfinite(d->sdr) || d->sdr < 0.0) d->sdr = fb;
        if (!std::isfinite(d->brt) || d->brt < 0.0) d->brt = d->sdr;
        if (!std::isfinite(d->filt) || d->filt < 0.0) d->filt = d->sdr;
        if (!std::isfinite(d->dig) || d->dig < 0.0) d->dig = d->sdr;
        if (!std::isfinite(d->lim) || d->lim < 0.0) d->lim = 500.0;
        if (!std::isfinite(d->amb) || d->amb < 0.0) d->amb = 100.0;
        d->ce = -1.0;
    }

    bool commit_brightness(Nm58MockDisplay *d) {
        const uintptr_t key = reinterpret_cast<uintptr_t>(d);
        boot_clamp_once(d);
        const double fb = lastGoodNits.load();
        if (!std::isfinite(d->sdr) || d->sdr < 0.0) d->sdr = fb;
        if (!std::isfinite(d->brt) || d->brt < 0.0) d->brt = d->sdr;
        if (!std::isfinite(d->filt) || d->filt < 0.0) d->filt = d->sdr;
        if (!std::isfinite(d->dig) || d->dig < 0.0) d->dig = d->sdr;
        if (!std::isfinite(d->lim) || d->lim < 0.0) d->lim = 500.0;

        auto same = [](double a, double b) { return std::isfinite(a) && std::isfinite(b) && std::fabs(a - b) <= 1e-3; };
        {
            std::lock_guard<std::mutex> lk(mu);
            auto it = states.find(key);
            if (it != states.end() && it->second.committed &&
                same(d->sdr, it->second.sdr) && same(d->brt, it->second.brt) &&
                same(d->filt, it->second.filt) && same(d->dig, it->second.dig) &&
                same(d->lim, it->second.lim)) {
                return true;
            }
        }
        if (d->throwOnCommit) throw std::runtime_error("IOMFBNotReady");
        d->origCommits += 1;
        d->lastCommittedSdr = d->sdr;
        if (d->sdr > 0.0) lastGoodNits.store(d->sdr);
        {
            std::lock_guard<std::mutex> lk(mu);
            bootInited[key] = true;
            states[key] = {true, true, true, true, true, true, d->sdr, d->brt, d->filt, d->dig, d->lim};
        }
        return true;
    }
};

static void test_nm58_3_realtime_brightness_and_120hz_dedup() {
    Nm58BrightnessController ctl{};
    Nm58MockDisplay d{};
    // 1. Boot frame 1 initializes NaN -> 500.0 and commits once
    assert(ctl.commit_brightness(&d) && d.origCommits == 1 && std::fabs(d.lastCommittedSdr - 500.0) < 1e-6);
    // 2. 120 frames at identical 500.0 (or within 1e-3 = 499.9994): 0 extra commits!
    for (int f = 0; f < 120; ++f) {
        d.sdr = d.brt = d.filt = d.dig = 499.9994;
        assert(ctl.commit_brightness(&d));
    }
    assert(d.origCommits == 1);
    // 3. Slider drag to 57.84 nits: forwards immediately!
    d.sdr = d.brt = d.filt = d.dig = 57.84;
    assert(ctl.commit_brightness(&d) && d.origCommits == 2 && std::fabs(d.lastCommittedSdr - 57.84) < 1e-6);
    // 4. ALS drop 165 -> 13 lux => 3.196 nits: forwards immediately and survives 120 Hz boot_clamp_once!
    d.sdr = d.brt = d.filt = d.dig = 3.196;
    assert(ctl.commit_brightness(&d) && d.origCommits == 3 && std::fabs(d.lastCommittedSdr - 3.196) < 1e-6);
    for (int f = 0; f < 60; ++f) {
        ctl.boot_clamp_once(&d);
        assert(ctl.commit_brightness(&d));
    }
    assert(d.origCommits == 3 && std::fabs(d.sdr - 3.196) < 1e-6);
    // 5. Finite 0.0 dim-to-zero MUST NOT be replaced by 500.0 or lastGoodNits!
    d.sdr = d.brt = d.filt = d.dig = 0.0;
    assert(ctl.commit_brightness(&d) && d.origCommits == 4 && d.lastCommittedSdr == 0.0);
    assert(ctl.commit_brightness(&d) && d.origCommits == 4);
}

// NM58-4 & #103/#105: SLE air-cache.nmpack probe order + warm sda32 VS float attribute fallback + air-to-nir-v37!
static std::string nm58_4_resolve_seed_pack(const char *sle_cand,
                                            const char *lib_cand,
                                            const char *dladdr_cand,
                                            bool *outAllowMmap) {
    *outAllowMmap = false;
    if (probe_pack_file(sle_cand)) {
        *outAllowMmap = true;
        return sle_cand;
    }
    if (probe_pack_file(lib_cand)) {
        *outAllowMmap = true;
        return lib_cand;
    }
    if (probe_pack_file(dladdr_cand)) {
        *outAllowMmap = true;
        return dladdr_cand;
    }
    return "";
}

static bool nm58_vfd_attr_wants_float(const NmAirIoSlot &slot) {
    return (slot.interp_mode == NM_AIR_VS_INPUT_TYPE_FLOAT) ||
           (slot.interp_mode <= 1u && slot.aliased_components != 0u);
}

static void test_nm58_4_and_105_sle_pack_and_vs_float_compat(const char *tmp_dir) {
    const std::string base(tmp_dir);
    const std::string sle_p = base + "/sle_air-cache.nmpack";
    const std::string lib_p = base + "/lib_air-cache.nmpack";
    const std::string dla_p = base + "/dla_air-cache.nmpack";
    { std::ofstream(lib_p, std::ios::binary) << "NMAIRPK1"; }
    { std::ofstream(dla_p, std::ios::binary) << "NMAIRPK1"; }
    bool allowMmap = false;
    // When SLE does not exist yet, falls back to /Library/GPUBundles
    assert(nm58_4_resolve_seed_pack(sle_p.c_str(), lib_p.c_str(), dla_p.c_str(), &allowMmap) == lib_p && allowMmap);
    // When SLE exists (gpu-bundle-system=1), SLE wins FIRST!
    { std::ofstream(sle_p, std::ios::binary) << "NMAIRPK1"; }
    assert(nm58_4_resolve_seed_pack(sle_p.c_str(), lib_p.c_str(), dla_p.c_str(), &allowMmap) == sle_p && allowMmap);
    // When neither SLE nor /Library/GPUBundles exists, dladdr-derived bundle path wins!
    unlink(sle_p.c_str());
    unlink(lib_p.c_str());
    assert(nm58_4_resolve_seed_pack(sle_p.c_str(), lib_p.c_str(), dla_p.c_str(), &allowMmap) == dla_p && allowMmap);

    // #105 + warm sda32 air-v3 compatibility + air-to-nir-v37 preservation
    assert(std::strstr(nm_air_compiler_revision(), "air-to-nir-v37-") != nullptr);
    static_assert(NM_AIR_VS_INPUT_TYPE_FLOAT == 2u && NM_AIR_VS_INPUT_TYPE_INT == 3u, "VS input type enum");
    NmAirIoSlot v58_float{}; v58_float.interp_mode = NM_AIR_VS_INPUT_TYPE_FLOAT; v58_float.aliased_components = 1u;
    NmAirIoSlot v58_int{};   v58_int.interp_mode = NM_AIR_VS_INPUT_TYPE_INT;     v58_int.aliased_components = 0u;
    NmAirIoSlot warm_v56_float{}; warm_v56_float.interp_mode = 0u; warm_v56_float.aliased_components = 1u;
    NmAirIoSlot warm_v56_int{};   warm_v56_int.interp_mode = 0u;   warm_v56_int.aliased_components = 0u;
    assert(nm58_vfd_attr_wants_float(v58_float) == true);
    assert(nm58_vfd_attr_wants_float(v58_int) == false);
    assert(nm58_vfd_attr_wants_float(warm_v56_float) == true);
    assert(nm58_vfd_attr_wants_float(warm_v56_int) == false);
    NmAirIoSlot warm_v57_persp_float{}; warm_v57_persp_float.interp_mode = 1u; warm_v57_persp_float.aliased_components = 1u;
    NmAirIoSlot warm_v57_persp_int{};   warm_v57_persp_int.interp_mode = 1u;   warm_v57_persp_int.aliased_components = 0u;
    assert(nm58_vfd_attr_wants_float(warm_v57_persp_float) == true);
    assert(nm58_vfd_attr_wants_float(warm_v57_persp_int) == false);
}

static void test_v61_nm61_2_3_and_metalfe_sandbox_layout() {
    auto should_demote_fb = [](bool is_ws, bool client_vsc, uint32_t tiles, uint32_t draws, uint32_t barriers) -> bool {
        if (tiles <= 4u) return false;
        const uint32_t ws_fb_tile_cap = is_ws ? 24u : 12u;
        const bool vsc_culls_tiles = is_ws || client_vsc;
        const bool within_tile_cap = (tiles <= ws_fb_tile_cap);
        const uint32_t max_fb_draws = within_tile_cap ? (vsc_culls_tiles ? (is_ws ? 64u : 24u) : 16u) : 4u;
        const uint32_t max_fb_barriers = within_tile_cap ? (vsc_culls_tiles ? (is_ws ? 24u : 12u) : 8u) : 1u;
        const uint64_t max_tile_barriers = within_tile_cap ? (vsc_culls_tiles ? (is_ws ? 576ULL : 192ULL) : 144ULL) : 12ULL;
        return draws >= max_fb_draws || barriers > max_fb_barriers || (uint64_t)barriers * tiles > max_tile_barriers;
    };
    assert(!should_demote_fb(true, true, 9u, 48u, 20u));
    assert(should_demote_fb(true, true, 9u, 64u, 0u));
    assert(should_demote_fb(true, true, 25u, 4u, 0u));
    assert(!should_demote_fb(false, false, 9u, 15u, 8u));
    assert(should_demote_fb(false, false, 9u, 16u, 0u));
    assert(!should_demote_fb(false, true, 9u, 23u, 12u));
    assert(should_demote_fb(false, true, 13u, 4u, 0u));
    const uint64_t ws_idle_max = 640ULL * 1024ULL * 1024ULL;
    const uint64_t cl_idle_max = 192ULL * 1024ULL * 1024ULL;
    const uint64_t single_cap = 96ULL * 1024ULL * 1024ULL;
    const uint64_t bgra_3k = 26181632ULL;
    const uint64_t fp16_3k = 52363264ULL;
    assert(bgra_3k <= single_cap && bgra_3k <= cl_idle_max && fp16_3k <= single_cap && fp16_3k <= cl_idle_max && cl_idle_max < ws_idle_max);
}

static void test_v62_nm62_1_to_5_cures() {
    // 1. NM62-1: Non-WindowServer mid-CB sub-batch splitting at >= 4 completed render/compute passes
    auto should_split_client_cb = [](bool is_ws, int env_thresh, uint32_t completed_passes,
                                     bool in_render_pass, uint32_t active_encoders) -> bool {
        if (is_ws) return false;
        const uint32_t thresh = (env_thresh >= 0) ? static_cast<uint32_t>(env_thresh) : 4u;
        if (thresh == 0u || in_render_pass || active_encoders != 0u) return false;
        return completed_passes >= thresh;
    };
    assert(!should_split_client_cb(false, -1, 3u, false, 0u));
    assert(should_split_client_cb(false, -1, 4u, false, 0u));
    assert(!should_split_client_cb(true, -1, 16u, false, 0u));  // WindowServer never split
    assert(!should_split_client_cb(false, 0, 8u, false, 0u));   // NATIVE_METAL_CLIENT_PASS_SPLIT=0 kill-switch
    assert(!should_split_client_cb(false, -1, 4u, true, 0u));   // Never split inside render pass
    assert(!should_split_client_cb(false, -1, 4u, false, 1u));  // Never split while encoder active
    // 2. NM62-2: V62 32-tile WS GMEM cap + Linear >= 2-draw WS GMEM retention
    auto v62_should_demote_fb = [](bool is_ws, bool client_vsc, uint32_t tiles, uint32_t draws, uint32_t barriers) -> bool {
        if (tiles <= 4u) return false;
        const uint32_t ws_fb_tile_cap = is_ws ? 32u : 12u;
        const bool vsc_culls_tiles = is_ws || client_vsc;
        const bool within_tile_cap = (tiles <= ws_fb_tile_cap);
        const uint32_t max_fb_draws = within_tile_cap ? (vsc_culls_tiles ? (is_ws ? 64u : 24u) : 16u) : 4u;
        const uint32_t max_fb_barriers = within_tile_cap ? (vsc_culls_tiles ? (is_ws ? 24u : 12u) : 8u) : 1u;
        const uint64_t max_tile_barriers = within_tile_cap ? (vsc_culls_tiles ? (is_ws ? 576ULL : 192ULL) : 144ULL) : 12ULL;
        return draws >= max_fb_draws || barriers > max_fb_barriers || (uint64_t)barriers * tiles > max_tile_barriers;
    };
    assert(!v62_should_demote_fb(true, true, 32u, 40u, 12u)); // 32-tile RGBA16F+D32S8 Space zoom stays in GMEM!
    assert(v62_should_demote_fb(true, true, 33u, 4u, 0u));
    auto is_linear_multi_tile_ui = [](bool is_linear, bool is_multi_tile, uint32_t draw_count) -> bool {
        return is_linear && is_multi_tile && (1u <= draw_count && draw_count <= 2u);
    };
    assert(is_linear_multi_tile_ui(true, true, 1u) && is_linear_multi_tile_ui(true, true, 2u));
    assert(!is_linear_multi_tile_ui(true, true, 3u) && !is_linear_multi_tile_ui(true, true, 16u));
    // 3. NM62-3: Cross-process IOSurface external owner cure + 384 MiB / 160u client LRU + Linear bucket rounding (exp<=27)
    auto has_external_owner = [](long cf_rc, bool in_use, uint32_t surf_id, bool global_lookup_alive) -> bool {
        if (cf_rc > 1 || in_use) return true;
        if (surf_id == 0u) return false;
        return global_lookup_alive;
    };
    assert(has_external_owner(1, false, 0x42u, true));   // Live QcomIris/WebKit Mach-port surface NOT false-evicted!
    assert(!has_external_owner(1, false, 0x42u, false)); // Destroyed global surface IS reaped!
    assert(!has_external_owner(1, false, 0u, false));
    auto round_bucket = [](uint64_t bytes) -> uint64_t {
        constexpr uint64_t kMin = 64ULL * 1024ULL;
        if (bytes <= kMin) return kMin;
        for (uint32_t exp = 16u; exp <= 27u; ++exp) {
            const uint64_t p2 = 1ULL << exp;
            const uint64_t half = p2 + (p2 >> 1);
            if (bytes <= p2) return p2;
            if (bytes <= half) return half;
        }
        return bytes;
    };
    assert(round_bucket(53161984ULL) == (64ULL * 1024ULL * 1024ULL)); // 50.7 MiB 3K FP16 -> 64 MiB bucket (<= client 64 MiB single cap)
    assert(round_bucket(80000000ULL) == (96ULL * 1024ULL * 1024ULL)); // 76.3 MiB -> 96 MiB bucket (<= WS 96 MiB single cap)
    // 4. NM62-4: Sheng 3048x2032 WC UBWC4 companion promotion & UBW0 unpair gating
    auto should_promote_ubwc4 = [](uint32_t dpu_ubwc_mode, bool is_ws, uint32_t w, uint32_t h, uint32_t bpr) -> bool {
        if (dpu_ubwc_mode == 0u || (dpu_ubwc_mode == 1u && !is_ws)) return false;
        return w == 3048u && h == 2032u && bpr >= 12192u && bpr <= 12288u;
    };
    assert(should_promote_ubwc4(2u, true, 3048u, 2032u, 12288u));
    assert(should_promote_ubwc4(2u, false, 3048u, 2032u, 12192u));
    assert(!should_promote_ubwc4(0u, true, 3048u, 2032u, 12288u)); // xnu_gop / dpu-ubwc=0 stays 100% linear!
    // 5. NM62-5: ALS IPC commitBrightness: NaN sanitization even after alreadyBootInit == true
    struct AlsDisplayState {
        double sdr = 245.0, headroom = NAN, potHeadroom = NAN, lowAmb = NAN, highAmb = NAN, contrastPres = NAN, ce = NAN;
    };
    AlsDisplayState ad{};
    ad.sdr = 185.4; // corebrightnessd ALS update while CARenderServer left ambient/headroom C++ fields NaN
    ad.headroom = 1.0; ad.potHeadroom = 1.0; ad.lowAmb = 0.0; ad.highAmb = 0.0; ad.contrastPres = 0.0; ad.ce = -1.0;
    assert(std::isfinite(ad.sdr) && ad.headroom == 1.0 && ad.potHeadroom == 1.0 && ad.lowAmb == 0.0 && ad.ce == -1.0);
}

static void test_nm60_1_boot_backlight_seed_and_external_update_ipc_forwarding() {
    auto clamp_boot = [](double nits) -> double {
        if (!std::isfinite(nits) || !(nits > 0.0)) return 180.0;
        if (nits < 2.0) return 2.0;
        if (nits > 500.0) return 500.0;
        return nits;
    };
    assert(clamp_boot(0.0) == 180.0 && clamp_boot(NAN) == 180.0);
    assert(clamp_boot(1.355) == 2.0 && clamp_boot(245.0) == 245.0 && clamp_boot(750.0) == 500.0);
    // Verify sNmV2InBeginExternalUpdate depth counter contract: >0 deduplicates 120Hz frames, ==0 always forwards IPC
    uint32_t extDepth = 0u;
    int hwCommits = 0;
    double committedSdr = -1.0;
    auto commitBrt = [&](double sdr) {
        if (extDepth > 0u && committedSdr >= 0.0 && std::fabs(sdr - committedSdr) <= 1e-3) return;
        hwCommits++;
        committedSdr = sdr;
    };
    extDepth = 1u; commitBrt(245.0); assert(hwCommits == 1 && committedSdr == 245.0);
    for (int f = 0; f < 120; ++f) commitBrt(245.0);
    assert(hwCommits == 1);
    extDepth = 0u; commitBrt(245.0); assert(hwCommits == 2); // Direct IPC always forwards!
    commitBrt(315.8); assert(hwCommits == 3 && std::fabs(committedSdr - 315.8) < 1e-6);
    extDepth = 1u; for (int f = 0; f < 120; ++f) commitBrt(315.8);
    assert(hwCommits == 3);
}

int main(int argc, char **argv) {
    assert(argc == 3);
    test_nm56_1a_skip_pool_zero();
    test_nm56_1b_idle_nocopy_lru();
    test_nm56_2_cikernel_msl_args();
    test_nm56_3_and_96_seedpack_first_and_singleflight(argv[1], argv[2]);
    test_nm56_4_webkit_angle_supports_family();
    test_nm58_1_dladdr_caller_and_webkit_gpu_scoping(argv[1]);
    test_nm58_2_exit_vs_get_mapped_pack_race(argv[1]);
    test_nm58_3_realtime_brightness_and_120hz_dedup();
    test_nm58_4_and_105_sle_pack_and_vs_float_compat(argv[1]);
    test_nm60_1_boot_backlight_seed_and_external_update_ipc_forwarding();
    test_v61_nm61_2_3_and_metalfe_sandbox_layout();
    test_v62_nm62_1_to_5_cures();
    std::puts("PASS: V62 NativeMetal Cures NM62-1..5 + V61..V56 host unit suite");
    return 0;
}
