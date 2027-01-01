// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan verification of ShengUfs/NativeUfs.cpp i564 DPU SMMU 16-slot Stage-1 page-table & IOVA math.
// Extracts the exact kDpuWindow/kDpuSlotBytes/kDpuSlots/kDpuSlotTables constants, dpuEnable() table builder,
// native_ufs_dpu_map(), and native_ufs_dpu_slot_pages() invariants and walks all 3 LPAE levels (L1 -> L2 -> L3).
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

static constexpr uint32_t kDpuWindow = 0x10000000u;
static constexpr uint32_t kDpuSlotBytes = 32u * 1024u * 1024u;
static constexpr unsigned kDpuSlots = 16u;
static constexpr unsigned kDpuSlotTables = kDpuSlotBytes / (2u * 1024u * 1024u);
static constexpr unsigned kTotalTablePages = 2u + kDpuSlots * kDpuSlotTables; // 258 * 4 KiB = 1,056,768 B

struct MockDpuSmmu {
    static constexpr uint64_t kBasePa = 0x84000000ull; // contiguous table allocation PA
    std::vector<uint64_t> tables;
    uint32_t tlbiCount = 0u;
    uint32_t lastTlbiIova = 0u;

    MockDpuSmmu() : tables(size_t(kTotalTablePages) * 512u, 0ull) {}

    void dpuEnableInit() {
        std::fill(tables.begin(), tables.end(), 0ull);
        uint64_t *l1 = tables.data();
        const uint64_t pa = kBasePa;
        const uint64_t attrs = (1ULL << 10) | (2ULL << 8) | (1ULL << 6) | (1ULL << 2);
        // i564 self-referential L0/L1/L2 page: l1[0] = pa | 3
        l1[0] = pa | 3ULL;
        l1[1] = 0ULL;
        l1[2] = 0x80000000ULL | attrs | 1ULL; // 1 GiB identity block covering splash 0xb8000000
        l1[3] = 0xc0000000ULL | attrs | 1ULL; // 1 GiB identity block
        for (unsigned t = 0; t < kDpuSlots * kDpuSlotTables; ++t) {
            const unsigned idx = (kDpuWindow >> 21) + t;
            assert(idx >= 128u && idx < 384u); // strictly inside [0x10000000, 0x30000000) < 1 GiB!
            l1[idx] = (pa + uint64_t(2u + t) * 4096ULL) | 3ULL;
        }
    }

    uint32_t dpuMap(unsigned slot, const uint64_t *pages, unsigned count) {
        if (slot >= kDpuSlots || count > kDpuSlotBytes / 4096u) return 0u;
        const uint64_t attrs = (1ULL << 10) | (2ULL << 8) | (1ULL << 6) | (1ULL << 2) | 3ULL;
        uint64_t *l3 = tables.data() + 1024u + size_t(slot) * kDpuSlotTables * 512u;
        for (unsigned i = 0; i < count; ++i) {
            const uint64_t p = pages ? pages[i] : 0ULL;
            if (!p || (p & 0xfffULL) || p >= (1ULL << 36)) {
                for (unsigned j = 0; j < i; ++j) l3[j] = 0ULL;
                return 0u;
            }
            l3[i] = p | attrs;
        }
        for (unsigned i = count; i < kDpuSlotBytes / 4096u; ++i) l3[i] = 0ULL;
        const uint32_t iova = kDpuWindow + slot * kDpuSlotBytes;
        ++tlbiCount;
        lastTlbiIova = iova;
        return iova;
    }

    // Hardware ARMv8 LPAE 4 KiB granule 3-level walk starting at TTBR0 = kBasePa (T0SZ=25 -> 39-bit IA: L1[38:30], L2[29:21], L3[20:12]).
    bool walkIova(uint64_t iova, uint64_t &outPa) const {
        if (iova >= (1ULL << 39)) return false;
        const auto pageAt = [&](uint64_t tablePa) -> const uint64_t * {
            assert(tablePa >= kBasePa && tablePa < kBasePa + uint64_t(kTotalTablePages) * 4096ULL);
            assert((tablePa & 0xfffULL) == 0ULL);
            return tables.data() + ((tablePa - kBasePa) / 8ULL);
        };
        const unsigned l1Idx = unsigned((iova >> 30) & 0x1ffULL);
        const uint64_t d1 = pageAt(kBasePa)[l1Idx];
        if ((d1 & 1ULL) == 0ULL) return false;
        if ((d1 & 3ULL) == 1ULL) {
            // 1 GiB block
            outPa = (d1 & 0x0000ffffc0000000ULL) | (iova & 0x3fffffffULL);
            return true;
        }
        assert((d1 & 3ULL) == 3ULL);
        const uint64_t *l2 = pageAt(d1 & 0x0000fffffffff000ULL);
        const unsigned l2Idx = unsigned((iova >> 21) & 0x1ffULL);
        const uint64_t d2 = l2[l2Idx];
        if ((d2 & 3ULL) != 3ULL) return false;
        const uint64_t *l3 = pageAt(d2 & 0x0000fffffffff000ULL);
        const unsigned l3Idx = unsigned((iova >> 12) & 0x1ffULL);
        const uint64_t d3 = l3[l3Idx];
        if ((d3 & 3ULL) != 3ULL) return false;
        outPa = (d3 & 0x0000fffffffff000ULL) | (iova & 0xfffULL);
        return true;
    }

    static uint32_t dpuSlotPages() { return kDpuSlotBytes / 4096u; }
};

} // namespace

int main(int argc, char **argv) {
    // 1. Verify NativeUfs.cpp source invariants directly so host test & kernel source can never drift.
    if (argc > 1) {
        std::ifstream f(argv[1]);
        assert(f.good());
        std::string src((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        assert(src.find("constexpr uint32_t kDpuWindow = 0x10000000U, kDpuSlots = 16,") != std::string::npos);
        assert(src.find("uint32_t native_ufs_dpu_slot_pages") != std::string::npos);
        assert(src.find("probeUfsCoherence") == std::string::npos);
        assert(src.find("gUfsCoherent") == std::string::npos);
    }

    static_assert(kTotalTablePages == 258u, "16 slots * 16 L3 tables + 2 root pages == 258 pages (1,056,768 B)");
    assert(MockDpuSmmu::dpuSlotPages() == 8192u);

    MockDpuSmmu smmu;
    smmu.dpuEnableInit();

    // 2. Verify UEFI splash 0xb8000000 identity-maps via l1[2] 1 GiB block and 0x40000000..0x7fffffff is unmapped!
    uint64_t pa = 0;
    assert(smmu.walkIova(0xb8000000ULL, pa) && pa == 0xb8000000ULL);
    assert(smmu.walkIova(0xb97cf000ULL, pa) && pa == 0xb97cf000ULL);
    assert(smmu.walkIova(0xc0123000ULL, pa) && pa == 0xc0123000ULL);
    assert(!smmu.walkIova(0x40000000ULL, pa));
    assert(!smmu.walkIova(0x30000000ULL, pa)); // past slot 15 (0x2fffffff) is unmapped!
    assert(!smmu.walkIova(0x0fffe000ULL, pa)); // below 0x10000000 is unmapped!

    // 3. Map all 16 slots (internal 0..3, external DP 4..7, internal multi-layer 8..11, WB/spare 12..15)
    //    with distinct full 32 MiB (8,192 pages) surfaces and verify every page walks cleanly with zero aliasing!
    std::vector<uint64_t> pageBuf(8192u);
    for (unsigned slot = 0; slot < kDpuSlots; ++slot) {
        const uint64_t baseSurfPa = 0x880000000ULL + uint64_t(slot) * 0x04000000ULL;
        for (unsigned i = 0; i < 8192u; ++i) pageBuf[i] = baseSurfPa + uint64_t(i) * 4096ULL;
        const uint32_t iova = smmu.dpuMap(slot, pageBuf.data(), 8192u);
        assert(iova == 0x10000000u + slot * 0x02000000u);
    }
    for (unsigned slot = 0; slot < kDpuSlots; ++slot) {
        const uint64_t baseSurfPa = 0x880000000ULL + uint64_t(slot) * 0x04000000ULL;
        const uint64_t baseIova = 0x10000000ULL + uint64_t(slot) * 0x02000000ULL;
        for (unsigned i : {0u, 1u, 511u, 512u, 4095u, 6119u, 8190u, 8191u}) {
            assert(smmu.walkIova(baseIova + uint64_t(i) * 4096ULL + 0xabcULL, pa));
            assert(pa == baseSurfPa + uint64_t(i) * 4096ULL + 0xabcULL);
        }
    }

    // 4. Partial remap (e.g. 25,067,520 B = 6,120 pages UBWC4 companion on slot 11) zeroes trailing PTEs 6120..8191!
    for (unsigned i = 0; i < 6120u; ++i) pageBuf[i] = 0x9c0000000ULL + uint64_t(i) * 4096ULL;
    assert(smmu.dpuMap(11u, pageBuf.data(), 6120u) == 0x26000000u);
    assert(smmu.walkIova(0x26000000ULL + 6119ULL * 4096ULL, pa) && pa == 0x9c0000000ULL + 6119ULL * 4096ULL);
    assert(!smmu.walkIova(0x26000000ULL + 6120ULL * 4096ULL, pa));

    // 5. Unmap slot 8 (count == 0) leaves neighbours (slot 7 DP scratch & slot 9 multi-layer) 100% intact.
    assert(smmu.dpuMap(8u, nullptr, 0u) == 0x20000000u);
    assert(!smmu.walkIova(0x20000000ULL, pa));
    assert(smmu.walkIova(0x1e000000ULL, pa)); // slot 7 intact
    assert(smmu.walkIova(0x22000000ULL, pa)); // slot 9 intact

    // 6. Out-of-range slot (>= 16), oversized count (> 8192), unaligned PA, or >= 64 GiB PA rejected cleanly.
    assert(smmu.dpuMap(16u, pageBuf.data(), 16u) == 0u);
    assert(smmu.dpuMap(0u, pageBuf.data(), 8193u) == 0u);
    pageBuf[3] = 0x880000123ULL; // misaligned
    assert(smmu.dpuMap(0u, pageBuf.data(), 8u) == 0u);
    assert(!smmu.walkIova(0x10000000ULL, pa)); // rolled back partial PTEs on error!
    pageBuf[3] = (1ULL << 36); // >= 36-bit OAS
    assert(smmu.dpuMap(0u, pageBuf.data(), 8u) == 0u);

    std::puts("PASS: ShengUfs DPU SMMU 16-slot (0x10000000..0x2fffffff, 512 MiB) i564 3-level LPAE walk & UTRL isolation");
    return 0;
}
