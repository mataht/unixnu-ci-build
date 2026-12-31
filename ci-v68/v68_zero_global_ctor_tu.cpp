// SPDX-License-Identifier: MIT
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <list>
#include <mutex>
#include <unordered_map>
#include "NativeMetalPsoCache.hpp"
#include "NativeMetalBinaryArchive.hpp"
#include "air_to_nir/air_cache_cabi.h"

static constinit std::atomic<uint32_t> sPendingDiskCacheWrites{0};

struct NMV2AirMemCache {
    static constexpr size_t kMaxEntries = 512u;
    static constexpr size_t kMaxTotalBytes = 16u * 1024u * 1024u;
    using Key = std::array<uint8_t, 32>;
    struct KeyHash {
        size_t operator()(const Key &k) const noexcept {
            size_t h = 0;
            std::memcpy(&h, k.data(), sizeof(h));
            return h;
        }
    };
    struct Entry {
        Key key;
        NmAirCompiledShader shader{};
        size_t bytes = 0;
    };
    std::mutex mu;
    std::list<Entry> lru;
    std::unordered_map<Key, std::list<Entry>::iterator, KeyHash> map;
    size_t totalBytes = 0;
};

NMV2AirMemCache &v68_air_mem_cache_singleton() {
    static NMV2AirMemCache *sCache = new NMV2AirMemCache();
    return *sCache;
}

uint32_t v68_pending_writes_probe() {
    return sPendingDiskCacheWrites.fetch_add(1u, std::memory_order_relaxed);
}
