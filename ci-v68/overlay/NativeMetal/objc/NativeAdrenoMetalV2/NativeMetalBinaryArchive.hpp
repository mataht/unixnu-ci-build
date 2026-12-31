// SPDX-License-Identifier: BSD-2-Clause-Patent
// Header-only cross-chip NMBA0001 Metal Binary Archive container codec, atomic Seatbelt-safe
// file I/O, and Objective-C++ Metal pipeline descriptor canonicalization (zero file-scope statics).
#pragma once

#if __has_include("air_to_nir/le_codec.hpp")
#include "air_to_nir/le_codec.hpp"
#else
#include "../../cpp/air-to-nir/include/air_to_nir/le_codec.hpp"
#endif

#if defined(__APPLE__)
#include <CommonCrypto/CommonDigest.h>
#include <TargetConditionals.h>
#endif

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

inline constexpr uint8_t kNmbaMagic[8] = {'N', 'M', 'B', 'A', '0', '0', '0', '1'};
inline constexpr uint32_t kNmbaFormatVersion = 1u;
inline constexpr uint32_t kNmbaHeaderBytes = 64u;
inline constexpr uint32_t kNmbaIndexEntryBytes = 96u;
inline constexpr uint32_t kNmbaMaxEntries = 65536u;
inline constexpr uint32_t kNmbaMaxMetaBytes = 1024u;
inline constexpr size_t kNmbaMaxFileBytes = 256u * 1024u * 1024u;
inline constexpr uint8_t kNmsbMagic[8] = {'N', 'M', 'S', 'B', '0', '0', '0', '1'};

enum NMV2BinaryArchiveEntryKind : uint32_t {
    kNMV2ArchiveEntryCompute = 1u,
    kNMV2ArchiveEntryRender  = 2u,
};

enum NMV2BinaryArchiveStageRole : uint32_t {
    kNMV2ArchiveStageCompute   = 1u,
    kNMV2ArchiveStageVertex    = 2u,
    kNMV2ArchiveStageFragment  = 3u,
    kNMV2ArchiveStageBinningVs = 4u,
};

enum NMV2BinaryArchiveStageCodec : uint32_t {
    kNMV2ArchiveCodecAirCacheNmac = 1u,
    kNMV2ArchiveCodecSynthetic    = 2u,
};

struct NMV2BinaryArchiveStageRecord {
    uint32_t role = 0u;
    uint32_t codec = 0u;
    std::array<uint8_t, 32> stage_key{};
    std::vector<uint8_t> blob;
};

struct NMV2BinaryArchiveEntry {
    std::array<uint8_t, 32> pipeline_key{};
    uint32_t chip_id = 0u;
    uint32_t compiler_abi_version = 0u;
    uint32_t entry_kind = 0u;
    std::string compiler_rev;
    std::vector<NMV2BinaryArchiveStageRecord> stages;
};

struct NMV2BinaryArchiveStore {
    std::mutex mu;
    uint32_t device_chip_id = 0u;
    uint32_t compiler_abi_version = 0u;
    std::string compiler_rev;
    std::vector<NMV2BinaryArchiveEntry> all_entries;
    std::map<std::array<uint8_t, 32>, size_t> compat_index;
};

struct NmbaSyntheticStageData {
    uint32_t function_type = 0u;
    uint8_t bitcode_hash[32]{};
    uint8_t fc_hash[32]{};
    std::vector<uint8_t> ir3_bytecode;
    std::vector<uint8_t> imm_words;
    int32_t consts_ubo_idx = -1;
    uint32_t constlen_vec4s = 0u;
    uint32_t instrlen_blocks = 0u;
};

namespace nmba_detail {

inline std::atomic<uint64_t> &tmp_seq() {
    static std::atomic<uint64_t> seq{1u};
    return seq;
}

inline bool write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        const ssize_t n = ::write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return true;
}

inline bool fsync_seatbelt_safe(int fd) {
#if defined(F_FULLFSYNC) && (!defined(__APPLE__) || (defined(TARGET_OS_OSX) && TARGET_OS_OSX))
    if (::fcntl(fd, F_FULLFSYNC) == 0) return true;
#endif
    if (::fsync(fd) == 0) return true;
    const int err = errno;
    return (err == EPERM || err == EACCES || err == ENOTSUP || err == EINVAL || err == EROFS);
}

} // namespace nmba_detail

inline void nmba_sha256_two_part(const void *a, size_t aLen, const void *b, size_t bLen, uint8_t out[32]) {
#if defined(__APPLE__)
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    auto feed = [&](const uint8_t *p, size_t rem) {
        if (!p) return;
        while (rem > 0u) {
            const size_t chunk = (rem > 0x40000000u) ? 0x40000000u : rem;
            CC_SHA256_Update(&ctx, p, static_cast<CC_LONG>(chunk));
            p += chunk;
            rem -= chunk;
        }
    };
    feed(static_cast<const uint8_t *>(a), aLen);
    feed(static_cast<const uint8_t *>(b), bLen);
    CC_SHA256_Final(out, &ctx);
#else
    static constexpr uint32_t kK[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    auto rotr = [](uint32_t x, uint32_t r) { return (x >> r) | (x << (32u - r)); };
    auto compress = [&](const uint8_t blk[64]) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(blk[i * 4]) << 24) |
                   (static_cast<uint32_t>(blk[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(blk[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(blk[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t ca = h[0], cb = h[1], cc = h[2], cd = h[3], ce = h[4], cf = h[5], cg = h[6], chh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = rotr(ce, 6) ^ rotr(ce, 11) ^ rotr(ce, 25);
            const uint32_t ch = (ce & cf) ^ ((~ce) & cg);
            const uint32_t t1 = chh + S1 + ch + kK[i] + w[i];
            const uint32_t S0 = rotr(ca, 2) ^ rotr(ca, 13) ^ rotr(ca, 22);
            const uint32_t maj = (ca & cb) ^ (ca & cc) ^ (cb & cc);
            const uint32_t t2 = S0 + maj;
            chh = cg; cg = cf; cf = ce; ce = cd + t1;
            cd = cc; cc = cb; cb = ca; ca = t1 + t2;
        }
        h[0] += ca; h[1] += cb; h[2] += cc; h[3] += cd;
        h[4] += ce; h[5] += cf; h[6] += cg; h[7] += chh;
    };
    uint8_t buf[64]{};
    size_t fill = 0u;
    uint64_t total_bits = 0u;
    auto feed = [&](const uint8_t *p, size_t n) {
        if (!p || n == 0u) return;
        total_bits += static_cast<uint64_t>(n) * 8u;
        size_t off = 0u;
        while (off < n) {
            const size_t take = std::min(n - off, 64u - fill);
            std::memcpy(buf + fill, p + off, take);
            fill += take;
            off += take;
            if (fill == 64u) {
                compress(buf);
                fill = 0u;
            }
        }
    };
    feed(static_cast<const uint8_t *>(a), aLen);
    feed(static_cast<const uint8_t *>(b), bLen);
    buf[fill++] = 0x80u;
    if (fill > 56u) {
        std::memset(buf + fill, 0, 64u - fill);
        compress(buf);
        fill = 0u;
    }
    std::memset(buf + fill, 0, 56u - fill);
    for (int i = 0; i < 8; ++i) {
        buf[56 + i] = static_cast<uint8_t>((total_bits >> ((7 - i) * 8)) & 0xFFu);
    }
    compress(buf);
    for (int i = 0; i < 8; ++i) {
        out[i * 4]     = static_cast<uint8_t>((h[i] >> 24) & 0xFFu);
        out[i * 4 + 1] = static_cast<uint8_t>((h[i] >> 16) & 0xFFu);
        out[i * 4 + 2] = static_cast<uint8_t>((h[i] >> 8) & 0xFFu);
        out[i * 4 + 3] = static_cast<uint8_t>(h[i] & 0xFFu);
    }
#endif
}

inline void nmba_sha256_bytes(const void *data, size_t len, uint8_t out[32]) {
    nmba_sha256_two_part(data, len, nullptr, 0u, out);
}

inline bool nmba_serialize_entry_payload(const NMV2BinaryArchiveEntry &ent, std::vector<uint8_t> &out) {
    out.clear();
    if (ent.compiler_rev.size() > 256u || ent.stages.empty() || ent.stages.size() > 4u) return false;
    nm::le::put_lstr(out, ent.compiler_rev);
    nm::le::put_u32(out, static_cast<uint32_t>(ent.stages.size()));
    for (const auto &st : ent.stages) {
        if (st.blob.empty() || st.blob.size() > (64u * 1024u * 1024u)) return false;
        nm::le::put_u32(out, st.role);
        nm::le::put_u32(out, st.codec);
        nm::le::put_bytes(out, st.stage_key.data(), 32u);
        nm::le::put_u32(out, static_cast<uint32_t>(st.blob.size()));
        nm::le::put_bytes(out, st.blob.data(), st.blob.size());
    }
    return true;
}

inline bool nmba_deserialize_entry_payload(const uint8_t *data,
                                           size_t len,
                                           uint32_t entryKind,
                                           std::string &outRev,
                                           std::vector<NMV2BinaryArchiveStageRecord> &outStages) {
    nm::le::Reader rd{data, len, 0u};
    if (!rd.get_lstr(outRev, 256u)) return false;
    uint32_t stageCount = 0u;
    if (!rd.get_u32(stageCount)) return false;
    if (entryKind == kNMV2ArchiveEntryCompute) {
        if (stageCount != 1u) return false;
    } else if (entryKind == kNMV2ArchiveEntryRender) {
        if (stageCount < 1u || stageCount > 3u) return false;
    } else {
        return false;
    }
    outStages.clear();
    outStages.reserve(stageCount);
    uint32_t seenRoleMask = 0u;
    for (uint32_t i = 0u; i < stageCount; ++i) {
        NMV2BinaryArchiveStageRecord rec{};
        uint32_t blobLen = 0u;
        if (!rd.get_u32(rec.role) || !rd.get_u32(rec.codec) ||
            !rd.get_bytes(rec.stage_key.data(), 32u) || !rd.get_u32(blobLen)) {
            return false;
        }
        if (rec.role < kNMV2ArchiveStageCompute || rec.role > kNMV2ArchiveStageBinningVs) return false;
        if (rec.codec != kNMV2ArchiveCodecAirCacheNmac && rec.codec != kNMV2ArchiveCodecSynthetic) return false;
        const uint32_t rbit = (1u << rec.role);
        if ((seenRoleMask & rbit) != 0u) return false;
        seenRoleMask |= rbit;
        if (blobLen == 0u || blobLen > (64u * 1024u * 1024u) || !rd.need(blobLen)) return false;
        rec.blob.resize(blobLen);
        if (!rd.get_bytes(rec.blob.data(), blobLen)) return false;
        outStages.push_back(std::move(rec));
    }
    if (rd.pos != len) return false;
    if (entryKind == kNMV2ArchiveEntryCompute) {
        return seenRoleMask == (1u << kNMV2ArchiveStageCompute);
    }
    constexpr uint32_t kRenderAllowedMask =
        (1u << kNMV2ArchiveStageVertex) |
        (1u << kNMV2ArchiveStageFragment) |
        (1u << kNMV2ArchiveStageBinningVs);
    return ((seenRoleMask & (1u << kNMV2ArchiveStageVertex)) != 0u) &&
           ((seenRoleMask & ~kRenderAllowedMask) == 0u);
}

inline bool nmba_serialize_archive_bytes(const NMV2BinaryArchiveStore &storeSnapshot,
                                         const std::vector<NMV2BinaryArchiveEntry> &entries,
                                         std::vector<uint8_t> &outFile) {
    outFile.clear();
    if (entries.size() > kNmbaMaxEntries) return false;
    if (storeSnapshot.compiler_rev.size() > 256u) return false;

    std::vector<const NMV2BinaryArchiveEntry *> sorted;
    sorted.reserve(entries.size());
    for (const auto &e : entries) sorted.push_back(&e);
    std::sort(sorted.begin(), sorted.end(), [](const NMV2BinaryArchiveEntry *a, const NMV2BinaryArchiveEntry *b) {
        if (a->chip_id != b->chip_id) return a->chip_id < b->chip_id;
        if (a->compiler_abi_version != b->compiler_abi_version) return a->compiler_abi_version < b->compiler_abi_version;
        if (a->entry_kind != b->entry_kind) return a->entry_kind < b->entry_kind;
        return a->pipeline_key < b->pipeline_key;
    });

    uint32_t primaryChip = storeSnapshot.device_chip_id;
    uint32_t primaryAbi = storeSnapshot.compiler_abi_version;
    if (!sorted.empty()) {
        primaryChip = sorted[0]->chip_id;
        primaryAbi = sorted[0]->compiler_abi_version;
        for (const auto *e : sorted) {
            if (e->chip_id != primaryChip) primaryChip = 0u;
            if (e->compiler_abi_version != primaryAbi) primaryAbi = 0u;
        }
    }

    std::vector<uint8_t> metaBuf;
    nm::le::put_lstr(metaBuf, storeSnapshot.compiler_rev);
    if (metaBuf.size() > kNmbaMaxMetaBytes) return false;

    std::vector<uint8_t> indexBuf;
    indexBuf.reserve(sorted.size() * kNmbaIndexEntryBytes);
    std::vector<uint8_t> payloadSection;
    std::vector<uint8_t> entPayload;

    for (const auto *e : sorted) {
        if (!nmba_serialize_entry_payload(*e, entPayload)) return false;
        const uint64_t off = static_cast<uint64_t>(payloadSection.size());
        const uint64_t len = static_cast<uint64_t>(entPayload.size());
        if (off + len > kNmbaMaxFileBytes) return false;
        uint8_t psha[32]{};
        nmba_sha256_bytes(entPayload.data(), entPayload.size(), psha);

        nm::le::put_bytes(indexBuf, e->pipeline_key.data(), 32u);
        nm::le::put_u32(indexBuf, e->chip_id);
        nm::le::put_u32(indexBuf, e->compiler_abi_version);
        nm::le::put_u32(indexBuf, e->entry_kind);
        nm::le::put_u32(indexBuf, 0u);
        nm::le::put_u64(indexBuf, off);
        nm::le::put_u64(indexBuf, len);
        nm::le::put_bytes(indexBuf, psha, 32u);

        nm::le::put_bytes(payloadSection, entPayload.data(), entPayload.size());
    }

    const size_t bodySize = metaBuf.size() + indexBuf.size() + payloadSection.size();
    if (bodySize > kNmbaMaxFileBytes - kNmbaHeaderBytes) return false;

    outFile.reserve(kNmbaHeaderBytes + bodySize);
    nm::le::put_bytes(outFile, kNmbaMagic, 8u);
    nm::le::put_u32(outFile, kNmbaFormatVersion);
    nm::le::put_u32(outFile, kNmbaHeaderBytes);
    nm::le::put_u32(outFile, primaryChip);
    nm::le::put_u32(outFile, primaryAbi);
    nm::le::put_u32(outFile, static_cast<uint32_t>(sorted.size()));
    nm::le::put_u32(outFile, static_cast<uint32_t>(metaBuf.size()));
    const size_t shaOffset = outFile.size();
    uint8_t zeroSha[32]{};
    nm::le::put_bytes(outFile, zeroSha, 32u);
    if (outFile.size() != kNmbaHeaderBytes) return false;

    nm::le::put_bytes(outFile, metaBuf.data(), metaBuf.size());
    nm::le::put_bytes(outFile, indexBuf.data(), indexBuf.size());
    nm::le::put_bytes(outFile, payloadSection.data(), payloadSection.size());

    uint8_t fileSha[32]{};
    nmba_sha256_two_part(outFile.data(), shaOffset,
                         outFile.data() + kNmbaHeaderBytes, outFile.size() - kNmbaHeaderBytes,
                         fileSha);
    std::memcpy(outFile.data() + shaOffset, fileSha, 32u);
    return true;
}

inline bool nmba_deserialize_archive_bytes(const uint8_t *raw,
                                           size_t rawSize,
                                           uint32_t deviceChipId,
                                           uint32_t expectedAbi,
                                           const std::string &expectedRev,
                                           NMV2BinaryArchiveStore &outStore,
                                           std::string *outErrMsg) {
    auto fail = [&](const std::string &msg) -> bool {
        if (outErrMsg) *outErrMsg = msg;
        return false;
    };
    if (!raw || rawSize < kNmbaHeaderBytes || rawSize > kNmbaMaxFileBytes) {
        return fail("binary archive file is truncated or exceeds size limit");
    }
    if (std::memcmp(raw, kNmbaMagic, 8u) != 0) {
        return fail("binary archive has invalid magic (not a NativeMetal NMBA archive)");
    }
    nm::le::Reader rd{raw, rawSize, 8u};
    uint32_t fmtVer = 0u, hdrSize = 0u, primaryChip = 0u, primaryAbi = 0u, entryCount = 0u, metaBytes = 0u;
    uint8_t fileSha[32]{};
    if (!(rd.get_u32(fmtVer) && rd.get_u32(hdrSize) && rd.get_u32(primaryChip) &&
          rd.get_u32(primaryAbi) && rd.get_u32(entryCount) && rd.get_u32(metaBytes) &&
          rd.get_bytes(fileSha, 32u))) {
        return fail("binary archive header is truncated");
    }
    if (fmtVer != kNmbaFormatVersion || hdrSize != kNmbaHeaderBytes || rd.pos != kNmbaHeaderBytes) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "unsupported binary archive format version %u", fmtVer);
        return fail(buf);
    }
    if (entryCount > kNmbaMaxEntries || metaBytes > kNmbaMaxMetaBytes ||
        static_cast<size_t>(metaBytes) > rawSize - kNmbaHeaderBytes) {
        return fail("binary archive header counts or metadata size invalid");
    }

    uint8_t calcFileSha[32]{};
    nmba_sha256_two_part(raw, 32u, raw + kNmbaHeaderBytes, rawSize - kNmbaHeaderBytes, calcFileSha);
    if (std::memcmp(calcFileSha, fileSha, 32u) != 0) {
        return fail("binary archive SHA-256 integrity verification failed");
    }

    nm::le::Reader metaRd{raw + kNmbaHeaderBytes, metaBytes, 0u};
    std::string headerRev;
    if (!metaRd.get_lstr(headerRev, 256u) || metaRd.pos != metaBytes) {
        return fail("binary archive metadata section is malformed");
    }

    const uint64_t indexStart = static_cast<uint64_t>(kNmbaHeaderBytes) + static_cast<uint64_t>(metaBytes);
    const uint64_t indexBytes = static_cast<uint64_t>(entryCount) * static_cast<uint64_t>(kNmbaIndexEntryBytes);
    if (indexBytes > static_cast<uint64_t>(rawSize) - indexStart) {
        return fail("binary archive index table exceeds file bounds");
    }
    const size_t payloadStart = static_cast<size_t>(indexStart + indexBytes);
    const size_t payloadTotal = rawSize - payloadStart;

    outStore.device_chip_id = deviceChipId;
    outStore.compiler_abi_version = expectedAbi;
    outStore.compiler_rev = expectedRev;
    outStore.all_entries.clear();
    outStore.compat_index.clear();

    if (entryCount == 0u) {
        if (payloadTotal != 0u) {
            return fail("empty binary archive has non-zero payload section");
        }
        if ((primaryChip != 0u && primaryChip != deviceChipId) ||
            (primaryAbi != 0u && primaryAbi != expectedAbi) ||
            (!headerRev.empty() && headerRev != expectedRev)) {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "empty binary archive target mismatch (file chip=0x%08x abi=0x%x rev=%s vs device chip=0x%08x abi=0x%x rev=%s)",
                          primaryChip, primaryAbi, headerRev.c_str(),
                          deviceChipId, expectedAbi, expectedRev.c_str());
            return fail(buf);
        }
        return true;
    }

    nm::le::Reader idxRd{raw + static_cast<size_t>(indexStart), static_cast<size_t>(indexBytes), 0u};
    outStore.all_entries.reserve(entryCount);
    uint64_t expectedOff = 0u;
    for (uint32_t i = 0u; i < entryCount; ++i) {
        NMV2BinaryArchiveEntry ent{};
        uint32_t rsv0 = 0u;
        uint64_t pOff = 0u, pLen = 0u;
        uint8_t pSha[32]{};
        if (!(idxRd.get_bytes(ent.pipeline_key.data(), 32u) &&
              idxRd.get_u32(ent.chip_id) &&
              idxRd.get_u32(ent.compiler_abi_version) &&
              idxRd.get_u32(ent.entry_kind) &&
              idxRd.get_u32(rsv0) &&
              idxRd.get_u64(pOff) &&
              idxRd.get_u64(pLen) &&
              idxRd.get_bytes(pSha, 32u))) {
            return fail("binary archive index entry is truncated");
        }
        if (rsv0 != 0u || (ent.entry_kind != kNMV2ArchiveEntryCompute && ent.entry_kind != kNMV2ArchiveEntryRender)) {
            return fail("binary archive index entry has invalid kind or reserved bits");
        }
        if (pLen == 0u || pOff != expectedOff || pLen > payloadTotal - pOff) {
            return fail("binary archive entry payload offset/length is overlapping, non-contiguous, or out of bounds");
        }
        expectedOff += pLen;
        const uint8_t *pPtr = raw + payloadStart + static_cast<size_t>(pOff);
        uint8_t calcPSha[32]{};
        nmba_sha256_bytes(pPtr, static_cast<size_t>(pLen), calcPSha);
        if (std::memcmp(calcPSha, pSha, 32u) != 0) {
            return fail("binary archive entry payload SHA-256 mismatch");
        }
        if (!nmba_deserialize_entry_payload(pPtr, static_cast<size_t>(pLen), ent.entry_kind, ent.compiler_rev, ent.stages)) {
            return fail("binary archive entry payload is corrupt");
        }

        const size_t newIdx = outStore.all_entries.size();
        const bool isCompat =
            (ent.chip_id == deviceChipId &&
             ent.compiler_abi_version == expectedAbi &&
             ent.compiler_rev == expectedRev);
        outStore.all_entries.push_back(std::move(ent));
        if (isCompat) {
            const auto &stored = outStore.all_entries[newIdx];
            if (outStore.compat_index.find(stored.pipeline_key) != outStore.compat_index.end()) {
                return fail("binary archive contains duplicate compatible pipeline key");
            }
            outStore.compat_index.emplace(stored.pipeline_key, newIdx);
        }
    }
    if (expectedOff != payloadTotal) {
        return fail("binary archive payload section has trailing unreferenced bytes");
    }

    if (outStore.compat_index.empty()) {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "binary archive contains no compatible entries for chip_id=0x%08x compiler_abi=0x%x rev=%s",
                      deviceChipId, expectedAbi, expectedRev.c_str());
        return fail(buf);
    }
    return true;
}

inline bool nmba_encode_synthetic_blob(const NmbaSyntheticStageData &s,
                                       uint32_t chipId,
                                       std::vector<uint8_t> &outBlob) {
    outBlob.clear();
    if (s.ir3_bytecode.empty()) return false;
    nm::le::put_bytes(outBlob, kNmsbMagic, 8u);
    nm::le::put_u32(outBlob, chipId);
    nm::le::put_u32(outBlob, s.function_type);
    nm::le::put_bytes(outBlob, s.bitcode_hash, 32u);
    nm::le::put_bytes(outBlob, s.fc_hash, 32u);
    nm::le::put_u32(outBlob, static_cast<uint32_t>(s.ir3_bytecode.size()));
    nm::le::put_bytes(outBlob, s.ir3_bytecode.data(), s.ir3_bytecode.size());
    nm::le::put_u32(outBlob, static_cast<uint32_t>(s.imm_words.size()));
    if (!s.imm_words.empty()) nm::le::put_bytes(outBlob, s.imm_words.data(), s.imm_words.size());
    nm::le::put_i32(outBlob, s.consts_ubo_idx);
    nm::le::put_u32(outBlob, s.constlen_vec4s);
    nm::le::put_u32(outBlob, s.instrlen_blocks);
    uint8_t sha[32]{};
    nmba_sha256_bytes(outBlob.data(), outBlob.size(), sha);
    nm::le::put_bytes(outBlob, sha, 32u);
    return true;
}

inline bool nmba_decode_synthetic_blob(const std::vector<uint8_t> &blob,
                                       uint32_t expectedChipId,
                                       uint32_t expectedFunctionType,
                                       NmbaSyntheticStageData &out) {
    out = {};
    if (blob.size() < 40u || std::memcmp(blob.data(), kNmsbMagic, 8u) != 0) return false;
    const size_t bodyLen = blob.size() - 32u;
    uint8_t calcSha[32]{};
    nmba_sha256_bytes(blob.data(), bodyLen, calcSha);
    if (std::memcmp(calcSha, blob.data() + bodyLen, 32u) != 0) return false;

    nm::le::Reader rd{blob.data(), bodyLen, 8u};
    uint32_t chipId = 0u, fnType = 0u, ir3Len = 0u, immLen = 0u;
    if (!rd.get_u32(chipId) || chipId != expectedChipId) return false;
    if (!rd.get_u32(fnType) || fnType != expectedFunctionType) return false;
    out.function_type = fnType;
    if (!rd.get_bytes(out.bitcode_hash, 32u) || !rd.get_bytes(out.fc_hash, 32u)) return false;
    if (!rd.get_u32(ir3Len) || ir3Len == 0u || ir3Len > (64u * 1024u * 1024u) || !rd.need(ir3Len)) return false;
    out.ir3_bytecode.resize(ir3Len);
    if (!rd.get_bytes(out.ir3_bytecode.data(), ir3Len)) return false;
    if (!rd.get_u32(immLen) || immLen > (16u * 1024u * 1024u) || !rd.need(immLen)) return false;
    out.imm_words.resize(immLen);
    if (immLen > 0u && !rd.get_bytes(out.imm_words.data(), immLen)) return false;

    const bool ok = rd.get_i32(out.consts_ubo_idx) &&
                    rd.get_u32(out.constlen_vec4s) &&
                    rd.get_u32(out.instrlen_blocks);
    return ok && (rd.pos == bodyLen);
}

inline const NMV2BinaryArchiveStageRecord *nmba_find_stage(const NMV2BinaryArchiveEntry &ent, uint32_t role) {
    for (const auto &st : ent.stages) {
        if (st.role == role) return &st;
    }
    return nullptr;
}

inline bool nmba_write_archive_file_atomic(const std::string &finalPath,
                                           const uint8_t *bytes,
                                           size_t len,
                                           std::string *outErrMsg,
                                           bool *outIsInternalErr) {
    if (outIsInternalErr) *outIsInternalErr = false;
    const size_t slash = finalPath.find_last_of('/');
    const std::string parentDir = (slash == std::string::npos) ? std::string(".")
                                : (slash == 0u ? std::string("/") : finalPath.substr(0u, slash));
    const std::string baseName = (slash == std::string::npos) ? finalPath : finalPath.substr(slash + 1u);
    if (baseName.empty()) {
        if (outErrMsg) *outErrMsg = "serializeToURL: URL has empty filename";
        return false;
    }

    char tmpName[64];
    std::snprintf(tmpName, sizeof(tmpName), ".nmba.%ld.%llu.tmp",
                  static_cast<long>(::getpid()),
                  static_cast<unsigned long long>(nmba_detail::tmp_seq().fetch_add(1u, std::memory_order_relaxed)));
    const std::string tmpPath = (parentDir == "/")
        ? ("/" + std::string(tmpName))
        : (parentDir + "/" + tmpName);

    const int fd = ::open(tmpPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) {
        const int savedErr = errno;
        if (outErrMsg) {
            *outErrMsg = std::string("failed to create temporary archive file: ") + std::strerror(savedErr);
        }
        return false;
    }

    int savedErr = 0;
    const bool wrote = nmba_detail::write_all_fd(fd, bytes, len);
    if (!wrote) savedErr = errno;
    const bool synced = wrote && nmba_detail::fsync_seatbelt_safe(fd);
    if (wrote && !synced) savedErr = errno;
    const bool closed = (::close(fd) == 0);
    if (synced && !closed) savedErr = errno;
    if (!synced || !closed) {
        (void)::unlink(tmpPath.c_str());
        if (outIsInternalErr) *outIsInternalErr = true;
        if (outErrMsg) {
            *outErrMsg = std::string("failed writing binary archive: ") + std::strerror(savedErr);
        }
        return false;
    }

    if (::rename(tmpPath.c_str(), finalPath.c_str()) != 0) {
        const int renameErr = errno;
        (void)::unlink(tmpPath.c_str());
        if (outErrMsg) {
            *outErrMsg = std::string("failed atomic rename of binary archive: ") + std::strerror(renameErr);
        }
        return false;
    }

    const int dfd = ::open(parentDir.c_str(), O_RDONLY | O_CLOEXEC);
    if (dfd >= 0) {
        (void)nmba_detail::fsync_seatbelt_safe(dfd);
        (void)::close(dfd);
    }
    return true;
}

inline bool nmba_read_archive_file_bounded(const std::string &path,
                                           std::vector<uint8_t> &outBytes,
                                           std::string *outErrMsg) {
    outBytes.clear();
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        const int savedErr = errno;
        if (outErrMsg) {
            *outErrMsg = "failed to open binary archive '" + path + "': " + std::strerror(savedErr);
        }
        return false;
    }
    struct stat fst{};
    if (::fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode)) {
        (void)::close(fd);
        if (outErrMsg) *outErrMsg = "binary archive path is not a regular file";
        return false;
    }
    if (fst.st_size < static_cast<off_t>(kNmbaHeaderBytes) ||
        static_cast<uint64_t>(fst.st_size) > kNmbaMaxFileBytes) {
        (void)::close(fd);
        if (outErrMsg) *outErrMsg = "binary archive file is truncated or exceeds maximum size";
        return false;
    }
    outBytes.resize(static_cast<size_t>(fst.st_size));
    size_t got = 0u;
    while (got < outBytes.size()) {
        const ssize_t n = ::read(fd, outBytes.data() + got, outBytes.size() - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            const int savedErr = errno;
            (void)::close(fd);
            outBytes.clear();
            if (outErrMsg) {
                *outErrMsg = std::string("failed reading binary archive: ") + std::strerror(savedErr);
            }
            return false;
        }
        if (n == 0) break;
        got += static_cast<size_t>(n);
    }
    (void)::close(fd);
    if (got != outBytes.size()) {
        outBytes.clear();
        if (outErrMsg) *outErrMsg = "short read while loading binary archive";
        return false;
    }
    return true;
}

#ifdef __OBJC__
inline uint32_t nmba_mtl_data_type_byte_size(MTLDataType dt) {
    switch (dt) {
        case MTLDataTypeBool:
        case MTLDataTypeChar:
        case MTLDataTypeUChar:   return 1u;
        case MTLDataTypeBool2:
        case MTLDataTypeChar2:
        case MTLDataTypeUChar2:
        case MTLDataTypeShort:
        case MTLDataTypeUShort:
        case MTLDataTypeHalf:
        case MTLDataTypeBFloat:  return 2u;
        case MTLDataTypeBool3:
        case MTLDataTypeChar3:
        case MTLDataTypeUChar3:  return 3u;
        case MTLDataTypeBool4:
        case MTLDataTypeChar4:
        case MTLDataTypeUChar4:
        case MTLDataTypeShort2:
        case MTLDataTypeUShort2:
        case MTLDataTypeHalf2:
        case MTLDataTypeBFloat2:
        case MTLDataTypeInt:
        case MTLDataTypeUInt:
        case MTLDataTypeFloat:   return 4u;
        case MTLDataTypeShort3:
        case MTLDataTypeUShort3:
        case MTLDataTypeHalf3:
        case MTLDataTypeBFloat3: return 6u;
        case MTLDataTypeShort4:
        case MTLDataTypeUShort4:
        case MTLDataTypeHalf4:
        case MTLDataTypeBFloat4:
        case MTLDataTypeInt2:
        case MTLDataTypeUInt2:
        case MTLDataTypeFloat2:
        case MTLDataTypeLong:
        case MTLDataTypeULong:   return 8u;
        case MTLDataTypeInt3:
        case MTLDataTypeUInt3:
        case MTLDataTypeFloat3:  return 12u;
        case MTLDataTypeInt4:
        case MTLDataTypeUInt4:
        case MTLDataTypeFloat4:
        case MTLDataTypeLong2:
        case MTLDataTypeULong2:  return 16u;
        case MTLDataTypeLong3:
        case MTLDataTypeULong3:  return 24u;
        case MTLDataTypeLong4:
        case MTLDataTypeULong4:  return 32u;
        default:                 return 0u;
    }
}

inline void nmba_append_common_key_prefix(std::vector<uint8_t> &buf,
                                          uint32_t entryKind,
                                          uint32_t chipId,
                                          uint32_t abiVersion,
                                          const char *compilerRev) {
    static constexpr char kDom[] = "NMBA-PIPE-KEY-V1";
    nm::le::put_bytes(buf, kDom, sizeof(kDom));
    nm::le::put_u32(buf, entryKind);
    nm::le::put_u32(buf, chipId);
    nm::le::put_u32(buf, abiVersion);
    nm::le::put_lstr(buf, std::string(compilerRev ? compilerRev : ""));
    const char *ir3Dbg = std::getenv("IR3_SHADER_DEBUG");
    nm::le::put_lstr(buf, std::string(ir3Dbg ? ir3Dbg : ""));
}

inline void nmba_append_buffer_mutabilities(std::vector<uint8_t> &buf,
                                            MTLPipelineBufferDescriptorArray *buffers) {
    for (NSUInteger i = 0u; i < 31u; ++i) {
        MTLPipelineBufferDescriptor *bd = buffers ? buffers[i] : nil;
        nm::le::put_u32(buf, bd ? static_cast<uint32_t>(bd.mutability) : 0u);
    }
}

inline void nmba_hash_mtl_fc_values(MTLFunctionConstantValues *cv, uint8_t outHash[32]) {
    std::vector<uint8_t> buf;
    static constexpr char kTag[] = "NMBA-FCV-V1";
    nm::le::put_bytes(buf, kTag, sizeof(kTag));
    if (cv) {
        SEL sIdx = NSSelectorFromString(@"index");
        SEL sName = NSSelectorFromString(@"name");
        SEL sType = NSSelectorFromString(@"dataType");
        SEL sData = NSSelectorFromString(@"data");
        struct CanonFc {
            uint32_t dt = 0u;
            uint32_t sz = 0u;
            uint8_t bytes[32]{};
        };
        std::map<std::string, CanonFc> namedMap;
        SEL namSel = NSSelectorFromString(@"newNamedConstantArray");
        if ([cv respondsToSelector:namSel]) {
            NSArray *arr = CFBridgingRelease(((void *(*)(id, SEL))objc_msgSend)(cv, namSel));
            for (id item in arr) {
                if (![item respondsToSelector:sName] || ![item respondsToSelector:sType] ||
                    ![item respondsToSelector:sData]) {
                    continue;
                }
                NSString *nm = ((NSString *(*)(id, SEL))objc_msgSend)(item, sName);
                const MTLDataType dt = ((MTLDataType (*)(id, SEL))objc_msgSend)(item, sType);
                const void *ptr = ((const void *(*)(id, SEL))objc_msgSend)(item, sData);
                const uint32_t sz = nmba_mtl_data_type_byte_size(dt);
                if (!nm || !ptr || sz == 0u || sz > 32u) continue;
                CanonFc cf{};
                cf.dt = static_cast<uint32_t>(dt);
                cf.sz = sz;
                std::memcpy(cf.bytes, ptr, sz);
                namedMap[std::string(nm.UTF8String ?: "")] = cf;
            }
        }
        std::map<uint32_t, CanonFc> indexedMap;
        SEL idxSel = NSSelectorFromString(@"newIndexedConstantArray");
        if ([cv respondsToSelector:idxSel]) {
            NSArray *arr = CFBridgingRelease(((void *(*)(id, SEL))objc_msgSend)(cv, idxSel));
            for (id item in arr) {
                if (![item respondsToSelector:sIdx] || ![item respondsToSelector:sType] ||
                    ![item respondsToSelector:sData]) {
                    continue;
                }
                const NSUInteger idx = ((NSUInteger (*)(id, SEL))objc_msgSend)(item, sIdx);
                const MTLDataType dt = ((MTLDataType (*)(id, SEL))objc_msgSend)(item, sType);
                const void *ptr = ((const void *(*)(id, SEL))objc_msgSend)(item, sData);
                const uint32_t sz = nmba_mtl_data_type_byte_size(dt);
                if (!ptr || sz == 0u || sz > 32u) continue;
                CanonFc cf{};
                cf.dt = static_cast<uint32_t>(dt);
                cf.sz = sz;
                std::memcpy(cf.bytes, ptr, sz);
                indexedMap[static_cast<uint32_t>(idx)] = cf;
            }
        }
        nm::le::put_u32(buf, static_cast<uint32_t>(namedMap.size()));
        for (const auto &[k, v] : namedMap) {
            nm::le::put_lstr(buf, k);
            nm::le::put_u32(buf, v.dt);
            nm::le::put_u32(buf, v.sz);
            nm::le::put_bytes(buf, v.bytes, v.sz);
        }
        nm::le::put_u32(buf, static_cast<uint32_t>(indexedMap.size()));
        for (const auto &[idx, v] : indexedMap) {
            nm::le::put_u32(buf, idx);
            nm::le::put_u32(buf, v.dt);
            nm::le::put_u32(buf, v.sz);
            nm::le::put_bytes(buf, v.bytes, v.sz);
        }
    }
    nmba_sha256_bytes(buf.data(), buf.size(), outHash);
}

inline void nmba_finalize_compute_pipeline_key(uint32_t chipId,
                                               uint32_t abiVersion,
                                               const char *compilerRev,
                                               const uint8_t csStageKey[32],
                                               MTLComputePipelineDescriptor *descriptor,
                                               std::array<uint8_t, 32> &outPipeKey) {
    std::vector<uint8_t> buf;
    buf.reserve(512u);
    nmba_append_common_key_prefix(buf, kNMV2ArchiveEntryCompute, chipId, abiVersion, compilerRev);
    nm::le::put_bytes(buf, csStageKey, 32u);
    nm::le::put_u8(buf, descriptor.threadGroupSizeIsMultipleOfThreadExecutionWidth ? 1u : 0u);
    nm::le::put_u32(buf, static_cast<uint32_t>(descriptor.maxTotalThreadsPerThreadgroup));
    nm::le::put_u32(buf, static_cast<uint32_t>(descriptor.maxCallStackDepth));
    nm::le::put_u8(buf, descriptor.supportIndirectCommandBuffers ? 1u : 0u);
    MTLStageInputOutputDescriptor *sio = descriptor.stageInputDescriptor;
    if (sio) {
        nm::le::put_u8(buf, 1u);
        nm::le::put_u32(buf, static_cast<uint32_t>(sio.indexType));
        nm::le::put_u32(buf, static_cast<uint32_t>(sio.indexBufferIndex));
        for (NSUInteger a = 0u; a < 31u; ++a) {
            MTLAttributeDescriptor *ad = sio.attributes[a];
            if (ad && ad.format != MTLAttributeFormatInvalid) {
                nm::le::put_u32(buf, static_cast<uint32_t>(a));
                nm::le::put_u32(buf, static_cast<uint32_t>(ad.format));
                nm::le::put_u32(buf, static_cast<uint32_t>(ad.offset));
                nm::le::put_u32(buf, static_cast<uint32_t>(ad.bufferIndex));
            }
        }
        nm::le::put_u32(buf, 0xFFFFFFFFu);
        for (NSUInteger l = 0u; l < 31u; ++l) {
            MTLBufferLayoutDescriptor *ld = sio.layouts[l];
            if (ld && (ld.stride != 0u || ld.stepFunction != MTLStepFunctionConstant || ld.stepRate != 1u)) {
                nm::le::put_u32(buf, static_cast<uint32_t>(l));
                nm::le::put_u64(buf, static_cast<uint64_t>(ld.stride));
                nm::le::put_u32(buf, static_cast<uint32_t>(ld.stepFunction));
                nm::le::put_u32(buf, static_cast<uint32_t>(ld.stepRate));
            }
        }
        nm::le::put_u32(buf, 0xFFFFFFFFu);
    } else {
        nm::le::put_u8(buf, 0u);
    }
    nmba_append_buffer_mutabilities(buf, descriptor.buffers);
    nmba_sha256_bytes(buf.data(), buf.size(), outPipeKey.data());
}

inline void nmba_finalize_render_pipeline_key(uint32_t chipId,
                                              uint32_t abiVersion,
                                              const char *compilerRev,
                                              const uint8_t vsStageKey[32],
                                              BOOL hasFs,
                                              const uint8_t fsStageKey[32],
                                              uint32_t reqSamples,
                                              uint32_t effSamples,
                                              MTLRenderPipelineDescriptor *descriptor,
                                              std::array<uint8_t, 32> &outPipeKey) {
    std::vector<uint8_t> buf;
    buf.reserve(1024u);
    nmba_append_common_key_prefix(buf, kNMV2ArchiveEntryRender, chipId, abiVersion, compilerRev);
    nm::le::put_bytes(buf, vsStageKey, 32u);
    nm::le::put_u8(buf, hasFs ? 1u : 0u);
    if (hasFs) nm::le::put_bytes(buf, fsStageKey, 32u);

    MTLVertexDescriptor *vd = descriptor.vertexDescriptor;
    if (vd) {
        nm::le::put_u8(buf, 1u);
        uint32_t usedBufMask = 0u;
        for (NSUInteger a = 0u; a < 31u; ++a) {
            MTLVertexAttributeDescriptor *ad = vd.attributes[a];
            if (ad && ad.format != MTLVertexFormatInvalid) {
                nm::le::put_u32(buf, static_cast<uint32_t>(a));
                nm::le::put_u32(buf, static_cast<uint32_t>(ad.format));
                nm::le::put_u32(buf, static_cast<uint32_t>(ad.offset));
                nm::le::put_u32(buf, static_cast<uint32_t>(ad.bufferIndex));
                if (ad.bufferIndex < 31u) usedBufMask |= (1u << static_cast<uint32_t>(ad.bufferIndex));
            }
        }
        nm::le::put_u32(buf, 0xFFFFFFFFu);
        for (NSUInteger l = 0u; l < 31u; ++l) {
            MTLVertexBufferLayoutDescriptor *ld = vd.layouts[l];
            const bool active = ((usedBufMask & (1u << static_cast<uint32_t>(l))) != 0u) ||
                                (ld && (ld.stride != 0u || ld.stepFunction != MTLVertexStepFunctionPerVertex || ld.stepRate != 1u));
            if (ld && active) {
                nm::le::put_u32(buf, static_cast<uint32_t>(l));
                nm::le::put_u64(buf, static_cast<uint64_t>(ld.stride));
                nm::le::put_u32(buf, static_cast<uint32_t>(ld.stepFunction));
                nm::le::put_u32(buf, static_cast<uint32_t>(ld.stepRate));
            }
        }
        nm::le::put_u32(buf, 0xFFFFFFFFu);
    } else {
        nm::le::put_u8(buf, 0u);
    }

    for (NSUInteger i = 0u; i < 8u; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = descriptor.colorAttachments[i];
        if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) {
            nm::le::put_u32(buf, 0u);
            continue;
        }
        nm::le::put_u32(buf, static_cast<uint32_t>(ca.pixelFormat));
        nm::le::put_u32(buf, static_cast<uint32_t>(ca.writeMask));
        nm::le::put_u8(buf, ca.isBlendingEnabled ? 1u : 0u);
        nm::le::put_u32(buf, static_cast<uint32_t>(ca.sourceRGBBlendFactor));
        nm::le::put_u32(buf, static_cast<uint32_t>(ca.destinationRGBBlendFactor));
        nm::le::put_u32(buf, static_cast<uint32_t>(ca.rgbBlendOperation));
        nm::le::put_u32(buf, static_cast<uint32_t>(ca.sourceAlphaBlendFactor));
        nm::le::put_u32(buf, static_cast<uint32_t>(ca.destinationAlphaBlendFactor));
        nm::le::put_u32(buf, static_cast<uint32_t>(ca.alphaBlendOperation));
    }
    nm::le::put_u32(buf, static_cast<uint32_t>(descriptor.depthAttachmentPixelFormat));
    nm::le::put_u32(buf, static_cast<uint32_t>(descriptor.stencilAttachmentPixelFormat));

    nm::le::put_u32(buf, reqSamples);
    nm::le::put_u32(buf, effSamples);
    nm::le::put_u8(buf, descriptor.isAlphaToCoverageEnabled ? 1u : 0u);
    nm::le::put_u8(buf, descriptor.isAlphaToOneEnabled ? 1u : 0u);
    nm::le::put_u8(buf, descriptor.isRasterizationEnabled ? 1u : 0u);
    nm::le::put_u32(buf, static_cast<uint32_t>(descriptor.inputPrimitiveTopology));
    nm::le::put_u8(buf, descriptor.supportIndirectCommandBuffers ? 1u : 0u);

    BOOL logicOpEnabled = NO;
    uint32_t logicOpCode = 3u;
    {
        SEL enSel = sel_registerName("isLogicOperationEnabled");
        SEL opSel = sel_registerName("logicOperation");
        if ([descriptor respondsToSelector:enSel] && ((BOOL (*)(id, SEL))objc_msgSend)(descriptor, enSel)) {
            logicOpEnabled = YES;
            if ([descriptor respondsToSelector:opSel]) {
                logicOpCode = static_cast<uint32_t>(((NSUInteger (*)(id, SEL))objc_msgSend)(descriptor, opSel) & 0xFu);
            }
        }
    }
    BOOL openGLModeEnabled = NO;
    {
        SEL glModeSel = sel_registerName("openGLModeEnabled");
        if ([descriptor respondsToSelector:glModeSel]) {
            openGLModeEnabled = ((BOOL (*)(id, SEL))objc_msgSend)(descriptor, glModeSel);
        }
    }
    nm::le::put_u8(buf, logicOpEnabled ? 1u : 0u);
    nm::le::put_u32(buf, logicOpCode);
    nm::le::put_u8(buf, openGLModeEnabled ? 1u : 0u);
    nmba_append_buffer_mutabilities(buf, descriptor.vertexBuffers);
    nmba_append_buffer_mutabilities(buf, descriptor.fragmentBuffers);

    nmba_sha256_bytes(buf.data(), buf.size(), outPipeKey.data());
}
#endif // __OBJC__
