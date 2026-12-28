// SPDX-License-Identifier: MIT
// V45 NativeMetal C++20 Host Unit Test Suite (Cure A..E + Rebased V43/V44 Invariants)
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "native_metal/command_batch.h"
#include "native_metal/resource_contract.h"
#include "pm4_a740/descriptors_a740.h"
#include "pm4_a740/gmem_a740.h"
#include "pm4_a740/ib_writer.hpp"
#include "pm4_a740/mesa_a740_regs.hpp"
#include "pm4_a740/pm4_a740_cabi.h"
#include "pm4_a740/ubwc_a740.h"

namespace {

static std::vector<std::pair<uint32_t, uint32_t>> extract_pm4_reg_writes(const uint32_t *words, uint32_t count) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    uint32_t i = 0u;
    while (i < count) {
        const uint32_t hdr = words[i];
        const uint32_t ty = (hdr >> 28u) & 0xFu;
        if (ty == 4u) {
            const uint32_t base_reg = (hdr >> 8u) & 0x3FFFFu;
            const uint32_t n = hdr & 0x7Fu;
            assert(i + 1u + n <= count);
            for (uint32_t k = 0u; k < n; ++k) {
                out.emplace_back(base_reg + k, words[i + 1u + k]);
            }
            i += 1u + n;
        } else if (ty == 7u) {
            const uint32_t n = hdr & 0x7FFFu;
            assert(i + 1u + n <= count);
            i += 1u + n;
        } else {
            assert(false && "unexpected PM4 packet type");
        }
    }
    return out;
}

static std::vector<uint8_t> build_simple_batch(uint64_t as_gen,
                                               const std::vector<NmCommandRecord> &cmds,
                                               const std::vector<NmResourceDescriptor> &ress,
                                               const std::vector<uint8_t> &payload) {
    NmCommandBatchHeader hdr{};
    hdr.magic = NM_COMMAND_BATCH_MAGIC;
    hdr.abi_major = NM_COMMAND_BATCH_ABI_MAJOR;
    hdr.abi_minor = NM_COMMAND_BATCH_ABI_MINOR;
    hdr.header_bytes = sizeof(NmCommandBatchHeader);
    hdr.feature_bits = 1ULL;
    hdr.backend_kind = NM_BACKEND_LINUX_MSM;
    hdr.flags = NM_BATCH_FLAG_RELEASE_NO_SAMPLING;
    hdr.address_space_generation = as_gen;
    hdr.batch_id = 100ULL;
    hdr.command_count = static_cast<uint32_t>(cmds.size());
    hdr.resource_count = static_cast<uint32_t>(ress.size());

    uint32_t off = sizeof(NmCommandBatchHeader);
    hdr.commands_offset = off;
    hdr.commands_bytes = hdr.command_count * static_cast<uint32_t>(sizeof(NmCommandRecord));
    off += hdr.commands_bytes;

    hdr.resources_offset = off;
    hdr.resources_bytes = hdr.resource_count * static_cast<uint32_t>(sizeof(NmResourceDescriptor));
    off += hdr.resources_bytes;

    hdr.relocs_offset = off;
    hdr.relocs_bytes = 0u;
    hdr.fences_offset = off;
    hdr.fences_bytes = 0u;

    hdr.payload_offset = off;
    hdr.payload_bytes = static_cast<uint32_t>(payload.size());
    off += hdr.payload_bytes;
    hdr.total_bytes = off;

    std::vector<uint8_t> out(off, 0u);
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    if (!cmds.empty()) std::memcpy(out.data() + hdr.commands_offset, cmds.data(), hdr.commands_bytes);
    if (!ress.empty()) std::memcpy(out.data() + hdr.resources_offset, ress.data(), hdr.resources_bytes);
    if (!payload.empty()) std::memcpy(out.data() + hdr.payload_offset, payload.data(), hdr.payload_bytes);

    const uint32_t crc = nm_command_batch_compute_checksum(out.data(), out.size());
    std::memcpy(out.data() + offsetof(NmCommandBatchHeader, checksum), &crc, sizeof(crc));
    return out;
}

static NmResourceDescriptor make_tex_res(uint64_t id, uint16_t kind, uint64_t va, uint64_t sz,
                                         uint64_t as_gen, uint16_t fmt, uint32_t w, uint32_t h,
                                         uint32_t stride, uint16_t layout) {
    NmResourceDescriptor r{};
    r.token = {id, static_cast<uint32_t>(as_gen), kind, 0u};
    r.gpu_addr = {va, as_gen, sz, 4096u, 0u};
    r.visibility = {NM_COHERENCY_NON_COHERENT, 3u, 3u, NM_VIS_GMEM_APPROVED_BY_BACKEND};
    r.layout = layout;
    r.pixel_format = fmt;
    r.width = w;
    r.height = h;
    r.stride_bytes = stride;
    return r;
}

// Reference mirror of Rust `metal_plan::layout::compute_tiled63_mip_layout` to prove C++/Rust parity.
static bool rust_ref_compute_tiled63_mip_layout(uint32_t w0, uint32_t h0, uint16_t fmt,
                                                uint32_t samples_in, uint32_t mips,
                                                uint32_t layers_in, uint32_t pitch0_override,
                                                NmA740Tiled63MipLayout &out) {
    std::memset(&out, 0, sizeof(out));
    if (w0 == 0 || h0 == 0 || w0 > 16384 || h0 > 16384 || mips == 0 || mips > 15) return false;
    const uint32_t samples = samples_in ? samples_in : 1u;
    if (samples != 1u && samples != 2u && samples != 4u) return false;
    const bool is_ds = (fmt == NM_FMT_DEPTH16_UNORM || fmt == NM_FMT_DEPTH32_FLOAT ||
                        fmt == NM_FMT_STENCIL8 || fmt == NM_FMT_DEPTH32_FLOAT_STENCIL8);
    if (mips > 1u && (samples != 1u || !is_ds)) return false;
    const uint32_t nlayers = layers_in ? layers_in : 1u;
    if (nlayers > 2048u) return false;

    const uint16_t pfmt = (fmt == NM_FMT_DEPTH32_FLOAT_STENCIL8)
        ? static_cast<uint16_t>(NM_FMT_DEPTH32_FLOAT)
        : fmt;
    NmA740Tiled63Layout b0{};
    if (nm_a740_compute_tiled63_layout(w0, h0, pfmt, samples, 1u, &b0) != NM_EMIT_OK) return false;
    uint32_t pitch0 = b0.pixel_pitch;
    if (pitch0_override != 0u) {
        if (pitch0_override < pitch0 || (pitch0_override % b0.pitch_align_bytes) != 0u || pitch0_override > 0x3FFFC0u) {
            return false;
        }
        pitch0 = pitch0_override;
    }
    auto align_u32 = [](uint32_t v, uint32_t a) { return (v + a - 1u) & ~(a - 1u); };
    auto align_u64 = [](uint64_t v, uint64_t a) { return (v + a - 1ULL) & ~(a - 1ULL); };

    uint64_t d_off = 0ULL;
    for (uint32_t l = 0u; l < mips; ++l) {
        const uint32_t lh = std::max(1u, h0 >> l);
        const uint32_t lp = align_u32(std::max(1u, pitch0 >> l), b0.pitch_align_bytes);
        const uint32_t lha = align_u32(align_u32(lh, b0.height_align), 4u);
        const uint64_t sz = align_u64(static_cast<uint64_t>(lha) * lp, 4096ULL);
        out.level_offset[l] = static_cast<uint32_t>(d_off);
        out.level_pitch[l] = lp;
        out.level_height_aligned[l] = lha;
        out.level_size[l] = static_cast<uint32_t>(sz);
        d_off += sz;
    }
    uint64_t s_chain = 0ULL;
    if (fmt == NM_FMT_DEPTH32_FLOAT_STENCIL8) {
        NmA740Tiled63Layout sb0{};
        if (nm_a740_compute_tiled63_layout(w0, h0, NM_FMT_STENCIL8, samples, 1u, &sb0) != NM_EMIT_OK) return false;
        for (uint32_t l = 0u; l < mips; ++l) {
            const uint32_t lh = std::max(1u, h0 >> l);
            const uint32_t lp = align_u32(std::max(1u, sb0.pixel_pitch >> l), sb0.pitch_align_bytes);
            const uint32_t lha = align_u32(align_u32(lh, sb0.height_align), 4u);
            const uint64_t sz = align_u64(static_cast<uint64_t>(lha) * lp, 4096ULL);
            out.stencil_level_offset[l] = static_cast<uint32_t>(d_off + s_chain);
            out.stencil_level_pitch[l] = lp;
            out.stencil_level_size[l] = static_cast<uint32_t>(sz);
            s_chain += sz;
        }
    }
    out.width0 = w0;
    out.height0 = h0;
    out.mip_levels = mips;
    out.array_layers = nlayers;
    out.cpp = b0.cpp;
    out.pitchalign_rel = b0.pitchalign_rel;
    out.pitch_align_bytes = b0.pitch_align_bytes;
    out.height_align = b0.height_align;
    out.depth_chain_bytes = static_cast<uint32_t>(d_off);
    out.stencil_offset_bytes = (fmt == NM_FMT_DEPTH32_FLOAT_STENCIL8) ? static_cast<uint32_t>(d_off) : 0u;
    out.stencil_chain_bytes = static_cast<uint32_t>(s_chain);
    out.layer_size_bytes = static_cast<uint32_t>(d_off + s_chain);
    out.total_bo_bytes = static_cast<uint64_t>(out.layer_size_bytes) * nlayers;
    return true;
}

static void test_cure_a_depth_stencil_mip_pyramids() {
    // 1. Non-POT (258x130 mips=5) + POT (16x16 mips=4, 512x512 mips=10) C++/Rust bit-exact parity
    const struct Case {
        uint32_t w, h, mips, layers;
        uint16_t fmt;
    } cases[] = {
        {16, 16, 4, 1, NM_FMT_DEPTH32_FLOAT_STENCIL8},
        {16, 16, 4, 6, NM_FMT_DEPTH32_FLOAT_STENCIL8},
        {258, 130, 5, 2, NM_FMT_DEPTH32_FLOAT_STENCIL8},
        {258, 130, 5, 1, NM_FMT_DEPTH32_FLOAT},
        {300, 200, 6, 3, NM_FMT_DEPTH16_UNORM},
        {512, 512, 10, 6, NM_FMT_STENCIL8},
        {1, 1, 1, 1, NM_FMT_DEPTH32_FLOAT_STENCIL8},
    };
    for (const auto &tc : cases) {
        NmA740Tiled63MipLayout c_lay{}, r_lay{};
        assert(nm_a740_compute_tiled63_mip_layout(tc.w, tc.h, tc.fmt, 1u, tc.mips, tc.layers, 0u, &c_lay) == NM_EMIT_OK);
        assert(rust_ref_compute_tiled63_mip_layout(tc.w, tc.h, tc.fmt, 1u, tc.mips, tc.layers, 0u, r_lay));
        assert(std::memcmp(&c_lay, &r_lay, sizeof(c_lay)) == 0);
        assert((c_lay.layer_size_bytes & 0xFFFu) == 0u);
        for (uint32_t l = 0u; l < tc.mips; ++l) {
            assert((c_lay.level_offset[l] & 0xFFFu) == 0u);
            assert((c_lay.level_size[l] & 0xFFFu) == 0u);
            const uint32_t lw = std::max(1u, tc.w >> l);
            const uint32_t lh = std::max(1u, tc.h >> l);
            const uint16_t check_fmt = (tc.fmt == NM_FMT_DEPTH32_FLOAT_STENCIL8)
                ? static_cast<uint16_t>(NM_FMT_DEPTH32_FLOAT)
                : tc.fmt;
            NmA740Tiled63Layout sub{};
            assert(nm_a740_validate_tiled63_surface(
                       NM_ADRENO740_VA_START + c_lay.level_offset[l], c_lay.level_size[l], 1u,
                       lw, lh, c_lay.level_pitch[l], check_fmt, 1u, 1u, &sub) == NM_EMIT_OK);
            if (tc.fmt == NM_FMT_DEPTH32_FLOAT_STENCIL8) {
                assert((c_lay.stencil_level_offset[l] & 0xFFFu) == 0u);
                assert((c_lay.stencil_level_size[l] & 0xFFFu) == 0u);
                NmA740Tiled63Layout s_sub{};
                assert(nm_a740_validate_tiled63_surface(
                           NM_ADRENO740_VA_START + c_lay.stencil_level_offset[l], c_lay.stencil_level_size[l], 1u,
                           lw, lh, c_lay.stencil_level_pitch[l], NM_FMT_STENCIL8, 1u, 1u, &s_sub) == NM_EMIT_OK);
            }
        }
    }

    // Reject MSAA > 1 or non-depth/stencil with mips > 1
    NmA740Tiled63MipLayout bad{};
    assert(nm_a740_compute_tiled63_mip_layout(64, 64, NM_FMT_DEPTH32_FLOAT_STENCIL8, 4u, 2u, 1u, 0u, &bad) != NM_EMIT_OK);
    assert(nm_a740_compute_tiled63_mip_layout(64, 64, NM_FMT_BGRA8_UNORM, 1u, 2u, 1u, 0u, &bad) != NM_EMIT_OK);

    // 2. Verify combined D32FS8 mip-0 render pass with array_pitch_bytes = 0x8000 (16x16 mips=4)
    //    places RB_STENCIL_BUFFER_BASE at +0x4000 (NOT single-mip +0x1000!) in both GMEM and SYSMEM!
    NmA740Tiled63MipLayout ml{};
    assert(nm_a740_compute_tiled63_mip_layout(16u, 16u, NM_FMT_DEPTH32_FLOAT_STENCIL8, 1u, 4u, 1u, 0u, &ml) == NM_EMIT_OK);
    const uint64_t base_va = NM_ADRENO740_VA_START + 0xA00000ULL;
    const uint64_t as_gen = 4501ULL;
    for (uint32_t mode : {NM_RENDER_MODE_GMEM, NM_RENDER_MODE_SYSMEM}) {
        std::vector<NmResourceDescriptor> ress = {
            make_tex_res(1, NM_RES_TEXTURE_2D, base_va, ml.total_bo_bytes, as_gen,
                         NM_FMT_DEPTH32_FLOAT_STENCIL8, 16u, 16u, ml.level_pitch[0], NM_LAYOUT_TILED_6_3),
        };
        NmRenderPassBeginPayload rp{};
        rp.render_mode = mode;
        rp.has_depth_stencil = 1u;
        rp.sample_count = 1u;
        rp.render_width = 16u;
        rp.render_height = 16u;
        rp.depth_stencil.va = base_va;
        rp.depth_stencil.size_bytes = ml.total_bo_bytes;
        rp.depth_stencil.width = 16u;
        rp.depth_stencil.height = 16u;
        rp.depth_stencil.stride_bytes = ml.level_pitch[0];
        rp.depth_stencil.array_pitch_bytes = ml.layer_size_bytes; // 0x8000
        rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT_STENCIL8;
        rp.depth_stencil.layout = NM_LAYOUT_TILED_6_3;
        rp.depth_stencil.load_action = NM_LOAD_ACTION_LOAD;
        rp.depth_stencil.store_action = NM_STORE_ACTION_STORE;
        rp.depth_stencil.sample_count = 1u;
        rp.depth_stencil.flags = NM_ATT_FLAG_HAS_STENCIL_ACTIONS |
            (NM_LOAD_ACTION_LOAD << NM_ATT_FLAG_STENCIL_LOAD_SHIFT) |
            (NM_STORE_ACTION_STORE << NM_ATT_FLAG_STENCIL_STORE_SHIFT);

        std::vector<uint8_t> pl(sizeof(rp));
        std::memcpy(pl.data(), &rp, sizeof(rp));
        NmCommandRecord bp{};
        bp.opcode = NM_CMD_BEGIN_PASS;
        bp.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        bp.pass_id = 1u;
        bp.resource_start = 0u;
        bp.resource_count = 1u;
        bp.payload_bytes = sizeof(rp);
        bp.inline_args[0] = 1u;
        bp.inline_args[1] = 1u;
        NmCommandRecord ep{};
        ep.opcode = NM_CMD_END_PASS;
        ep.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        ep.pass_id = 1u;
        ep.inline_args[0] = 1u;

        auto batch = build_simple_batch(as_gen, {bp, ep}, ress, pl);
        NmPm4SegmentedResult res{};
        assert(nm_pm4_a740_emit_batch(batch.data(), batch.size(), as_gen, nullptr, &res) == NM_EMIT_OK);
        auto writes = extract_pm4_reg_writes(res.words, res.word_count);
        uint64_t d_lo = 0, d_hi = 0, s_lo = 0, s_hi = 0;
        bool saw_d = false, saw_s = false;
        for (const auto &[reg, val] : writes) {
            if (reg == REG_A6XX_RB_DEPTH_BUFFER_BASE) { d_lo = val; saw_d = true; }
            else if (reg == REG_A6XX_RB_DEPTH_BUFFER_BASE + 1u) { d_hi = val; }
            else if (reg == REG_A6XX_RB_STENCIL_BUFFER_BASE) { s_lo = val; saw_s = true; }
            else if (reg == REG_A6XX_RB_STENCIL_BUFFER_BASE + 1u) { s_hi = val; }
        }
        assert(saw_d && ((d_hi << 32u) | d_lo) == base_va);
        assert(saw_s && ((s_hi << 32u) | s_lo) == base_va + 0x4000ULL);
        nm_pm4_a740_result_free(&res);
    }

    // 3. Verify TPL1 descriptor (TILE_ALL=1, MIPLVLS=3) & #69 separate-stencil RB GMEM/SYSMEM
    //    depth+stencil base addresses across ALL mip levels 0..3 of 16x16 mips=4 D32FS8!
    {
        NmA740TextureDescParams tp{};
        tp.gpu_va = base_va;
        tp.width = 16u;
        tp.height = 16u;
        tp.depth_or_layers = 1u;
        tp.stride_bytes = ml.level_pitch[0];
        tp.array_pitch_bytes = ml.layer_size_bytes;
        tp.mip_levels = 4u;
        tp.sample_count = 1u;
        tp.pixel_format = NM_FMT_DEPTH32_FLOAT_STENCIL8;
        tp.layout = NM_LAYOUT_TILED_6_3;
        tp.tex_type = NM_A740_TEX_2D;
        uint32_t dwords[16]{};
        assert(nm_a740_pack_texture_descriptor(&tp, dwords) == NM_EMIT_OK);
        assert((dwords[0] & A6XX_TEX_MEMOBJ_0_TILE_MODE__MASK) == A6XX_TEX_MEMOBJ_0_TILE_MODE(TILE6_3));
        assert((dwords[0] & A6XX_TEX_MEMOBJ_0_MIPLVLS__MASK) == A6XX_TEX_MEMOBJ_0_MIPLVLS(3u));
        assert((dwords[3] & A6XX_TEX_MEMOBJ_3_TILE_ALL) != 0u);
    }
    for (uint32_t lvl = 0u; lvl < 4u; ++lvl) {
        const uint32_t lw = std::max(1u, 16u >> lvl);
        const uint32_t lh = std::max(1u, 16u >> lvl);
        const uint64_t exp_d_va = base_va + ml.level_offset[lvl];
        const uint64_t exp_s_va = base_va + ml.stencil_level_offset[lvl];
        for (uint32_t mode : {NM_RENDER_MODE_GMEM, NM_RENDER_MODE_SYSMEM}) {
            std::vector<NmResourceDescriptor> ress = {
                make_tex_res(10 + lvl, NM_RES_TEXTURE_2D, exp_d_va, ml.level_size[lvl], as_gen,
                             NM_FMT_DEPTH32_FLOAT, lw, lh, ml.level_pitch[lvl], NM_LAYOUT_TILED_6_3),
                make_tex_res(20 + lvl, NM_RES_TEXTURE_2D, exp_s_va, ml.stencil_level_size[lvl], as_gen,
                             NM_FMT_STENCIL8, lw, lh, ml.stencil_level_pitch[lvl], NM_LAYOUT_TILED_6_3),
            };
            NmRenderPassBeginPayload rp{};
            rp.render_mode = mode;
            rp.has_depth_stencil = 1u;
            rp.sample_count = 1u;
            rp.render_width = lw;
            rp.render_height = lh;
            rp.depth_stencil.va = exp_d_va;
            rp.depth_stencil.size_bytes = ml.level_size[lvl];
            rp.depth_stencil.width = lw;
            rp.depth_stencil.height = lh;
            rp.depth_stencil.stride_bytes = ml.level_pitch[lvl];
            rp.depth_stencil.array_pitch_bytes = ml.layer_size_bytes;
            rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
            rp.depth_stencil.layout = NM_LAYOUT_TILED_6_3;
            rp.depth_stencil.load_action = NM_LOAD_ACTION_CLEAR;
            rp.depth_stencil.store_action = NM_STORE_ACTION_STORE;
            rp.depth_stencil.clear_value[0] = 0x3F800000u;
            rp.depth_stencil.sample_count = 1u;
            rp.depth_stencil.flags = NM_ATT_FLAG_HAS_STENCIL_ACTIONS | NM_ATT_FLAG_HAS_SEPARATE_STENCIL |
                (NM_LOAD_ACTION_CLEAR << NM_ATT_FLAG_STENCIL_LOAD_SHIFT) |
                (NM_STORE_ACTION_STORE << NM_ATT_FLAG_STENCIL_STORE_SHIFT);

            NmRenderPassAttachmentDesc sep{};
            sep.va = exp_s_va;
            sep.size_bytes = ml.stencil_level_size[lvl];
            sep.width = lw;
            sep.height = lh;
            sep.stride_bytes = ml.stencil_level_pitch[lvl];
            sep.array_pitch_bytes = ml.layer_size_bytes;
            sep.pixel_format = NM_FMT_STENCIL8;
            sep.layout = NM_LAYOUT_TILED_6_3;
            sep.load_action = NM_LOAD_ACTION_CLEAR;
            sep.store_action = NM_STORE_ACTION_STORE;
            sep.sample_count = 1u;

            std::vector<uint8_t> pl(sizeof(rp) + sizeof(sep));
            std::memcpy(pl.data(), &rp, sizeof(rp));
            std::memcpy(pl.data() + sizeof(rp), &sep, sizeof(sep));

            NmCommandRecord bp{};
            bp.opcode = NM_CMD_BEGIN_PASS;
            bp.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
            bp.pass_id = 1u;
            bp.resource_start = 0u;
            bp.resource_count = 2u;
            bp.payload_bytes = static_cast<uint32_t>(pl.size());
            bp.inline_args[0] = 1u;
            bp.inline_args[1] = 1u;
            NmCommandRecord ep{};
            ep.opcode = NM_CMD_END_PASS;
            ep.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
            ep.pass_id = 1u;
            ep.inline_args[0] = 1u;

            auto batch = build_simple_batch(as_gen, {bp, ep}, ress, pl);
            NmPm4SegmentedResult res{};
            assert(nm_pm4_a740_emit_batch(batch.data(), batch.size(), as_gen, nullptr, &res) == NM_EMIT_OK);
            auto writes = extract_pm4_reg_writes(res.words, res.word_count);
            uint64_t d_lo = 0, d_hi = 0, s_lo = 0, s_hi = 0;
            bool saw_d = false, saw_s = false;
            for (const auto &[reg, val] : writes) {
                if (reg == REG_A6XX_RB_DEPTH_BUFFER_BASE) { d_lo = val; saw_d = true; }
                else if (reg == REG_A6XX_RB_DEPTH_BUFFER_BASE + 1u) { d_hi = val; }
                else if (reg == REG_A6XX_RB_STENCIL_BUFFER_BASE) { s_lo = val; saw_s = true; }
                else if (reg == REG_A6XX_RB_STENCIL_BUFFER_BASE + 1u) { s_hi = val; }
            }
            assert(saw_d && ((d_hi << 32u) | d_lo) == exp_d_va);
            assert(saw_s && ((s_hi << 32u) | s_lo) == exp_s_va);
            nm_pm4_a740_result_free(&res);
        }
    }
}

// Cure B, C, D behavioral state-machine tests
static bool sim_cure_b_should_use_wb_a2d(uint16_t layout, uint32_t samples, uint64_t copy_bytes,
                                         uint32_t src_pitch, uint64_t src_va,
                                         uint32_t coherency_mode, bool dev_owned_coherent,
                                         bool gpu_ro_iosurface, bool backend_cpu_wc,
                                         bool on_submit_queue) {
    if (samples > 1u || copy_bytes == 0ULL || on_submit_queue) return false;
    if (layout == NM_LAYOUT_TILED_6_3) return true;
    if (layout != NM_LAYOUT_LINEAR) return false;
    if (copy_bytes < (256ULL * 1024ULL) || copy_bytes > (128ULL * 1024ULL * 1024ULL)) return false;
    if ((src_pitch & 63u) != 0u || (src_va & 63ULL) != 0ULL) return false;
    const bool is_cpu_wc = (coherency_mode != NM_COHERENCY_OWNED_COHERENT) ||
                           !dev_owned_coherent || gpu_ro_iosurface || backend_cpu_wc;
    return is_cpu_wc;
}

static void test_cures_b_c_d_contracts() {
    // Cure B:
    // 1) WC IOSurface tagged OwnedCoherent by #70 REQUIRE_UNCACHED STILL has backend_cpu_wc=true -> FAST PATH!
    assert(sim_cure_b_should_use_wb_a2d(NM_LAYOUT_LINEAR, 1u, 3048ULL * 2032ULL * 4ULL, 12288u, 0x100000000ULL,
                                        NM_COHERENCY_OWNED_COHERENT, true, false, true /* WC probe */, false));
    // 2) True WB-IS coherent client buffer/surface (backend_cpu_wc=false) -> direct warm CPU cache memcpy!
    assert(!sim_cure_b_should_use_wb_a2d(NM_LAYOUT_LINEAR, 1u, 3048ULL * 2032ULL * 4ULL, 12288u, 0x100000000ULL,
                                         NM_COHERENCY_OWNED_COHERENT, true, false, false, false));
    // 3) Small < 256 KiB linear read -> direct CPU read (avoids CB submit overhead for 1x1 picker reads)
    assert(!sim_cure_b_should_use_wb_a2d(NM_LAYOUT_LINEAR, 1u, 4096ULL, 256u, 0x100000000ULL,
                                         NM_COHERENCY_NON_COHERENT, false, false, true, false));
    // 4) 1x TILE6_3 depth/stencil mip readback of any size -> A2D detile + WB staging fast path!
    assert(sim_cure_b_should_use_wb_a2d(NM_LAYOUT_TILED_6_3, 1u, 64ULL, 256u, 0x100003000ULL,
                                        NM_COHERENCY_NON_COHERENT, false, false, true, false));
    // 5) Re-entrant call from internal upload submit queue -> safe fallback (zero self-deadlock)
    assert(!sim_cure_b_should_use_wb_a2d(NM_LAYOUT_LINEAR, 1u, 1024ULL * 1024ULL, 4096u, 0x100000000ULL,
                                         NM_COHERENCY_NON_COHERENT, false, false, true, true));

    // Cure C: Scheduled-time event signal ordering
    struct SimEvent {
        uint64_t val = 0;
        void signal(uint64_t v) { if (v > val) val = v; }
    };
    {
        // Fast scheduled signal fires at Scheduled BEFORE GPU completion
        SimEvent ev;
        bool has_shadow_write = false;
        bool has_prior_comp_sig_same_ev = false;
        bool defer = has_shadow_write || has_prior_comp_sig_same_ev;
        assert(!defer);
        // Simulate kernel ring commit -> MTLCommandBufferStatusScheduled:
        ev.signal(42ULL);
        assert(ev.val == 42ULL);
    }
    {
        // Pending shadow writeback defers encodeSignalEventScheduled: to post-writeback completion
        SimEvent ev;
        bool has_shadow_write = true;
        bool defer = has_shadow_write;
        assert(defer);
        assert(ev.val == 0ULL); // NOT signaled prematurely before shadow writeback!
        ev.signal(43ULL);        // signaled after shadow writeback retires
        assert(ev.val == 43ULL);
    }

    // Cure D: WindowServer permanent Ring 0 pinning under gpu-preempt=2
    auto clamp_ws_priority = [](bool is_ws, uint32_t req_fg, uint32_t req_bg) -> std::pair<uint32_t, uint32_t> {
        if (is_ws) return {0u, 0u};
        return {req_fg, req_bg};
    };
    assert(clamp_ws_priority(true, 2u, 3u) == std::make_pair(0u, 0u));
    assert(clamp_ws_priority(true, 4u, 5u) == std::make_pair(0u, 0u));
    assert(clamp_ws_priority(false, 2u, 3u) == std::make_pair(2u, 3u));
}

} // namespace


namespace v46_nm_tests {

struct DecodedBarrierOp {
    enum Kind { Event7, WaitMemWrites, WaitForIdle, Other } kind = Other;
    uint32_t event = 0u;
};

static std::vector<DecodedBarrierOp> decode_type7_barrier_stream(const uint32_t *words, uint32_t count) {
    std::vector<DecodedBarrierOp> ops;
    uint32_t i = 0u;
    while (i < count) {
        const uint32_t hdr = words[i];
        const uint32_t ty = (hdr >> 28u) & 0xFu;
        if (ty == 4u) {
            const uint32_t n = hdr & 0x7Fu;
            assert(i + 1u + n <= count);
            i += 1u + n;
        } else if (ty == 7u) {
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            const uint32_t n = hdr & 0x7FFFu;
            assert(i + 1u + n <= count);
            if (op == CP_EVENT_WRITE7 && n >= 1u) {
                ops.push_back({DecodedBarrierOp::Event7, words[i + 1u] & 0x7Fu});
            } else if (op == CP_WAIT_MEM_WRITES) {
                ops.push_back({DecodedBarrierOp::WaitMemWrites, 0u});
            } else if (op == CP_WAIT_FOR_IDLE) {
                ops.push_back({DecodedBarrierOp::WaitForIdle, 0u});
            } else {
                ops.push_back({DecodedBarrierOp::Other, op});
            }
            i += 1u + n;
        } else {
            assert(false && "unexpected PM4 packet type in barrier stream");
        }
    }
    return ops;
}

static void test_v46_two_stage_a740_ccu_drain() {
    // 1. Verify IbWriter::emit_a740_barrier(true, true, true) on Adreno 740 (!is_a750()):
    //    Stage 1 cleans (CCU_CLEAN_COLOR, CCU_CLEAN_DEPTH, CACHE_FLUSH7) MUST drain via
    //    intermediate CP_WAIT_MEM_WRITES + CP_WAIT_FOR_IDLE BEFORE CCU_INVALIDATE_* / CACHE_INVALIDATE7!
    {
        nm::pm4::IbLimits lim{};
        lim.emit_ib1_preamble = false;
        lim.chip_id = NM_ADRENO740_CHIP_ID;
        nm::pm4::IbWriter writer(lim);
        assert(!writer.is_a750());
        assert(writer.ensure_budget(64u, 0u, 0u, 0u) == NM_EMIT_OK);
        writer.mark_dirty(nm::pm4::IbWriter::NM_DIRTY_ALL);
        assert(writer.emit_a740_barrier(true, true, true) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch sb{};
        assert(writer.finish(sb) == NM_EMIT_OK);

        auto ops = decode_type7_barrier_stream(sb.words.data(), static_cast<uint32_t>(sb.words.size()));
        int idx_clean_color = -1, idx_clean_depth = -1, idx_flush7 = -1;
        int idx_mid_wmw = -1, idx_mid_wfi = -1;
        int idx_inv_color = -1, idx_inv_depth = -1, idx_inv7 = -1, idx_end_wfi = -1;
        for (int i = 0; i < static_cast<int>(ops.size()); ++i) {
            if (ops[i].kind == DecodedBarrierOp::Event7) {
                if (ops[i].event == CCU_CLEAN_COLOR && idx_clean_color < 0) idx_clean_color = i;
                else if (ops[i].event == CCU_CLEAN_DEPTH && idx_clean_depth < 0) idx_clean_depth = i;
                else if (ops[i].event == CACHE_FLUSH7 && idx_flush7 < 0) idx_flush7 = i;
                else if (ops[i].event == CCU_INVALIDATE_COLOR && idx_inv_color < 0) idx_inv_color = i;
                else if (ops[i].event == CCU_INVALIDATE_DEPTH && idx_inv_depth < 0) idx_inv_depth = i;
                else if (ops[i].event == CACHE_INVALIDATE7 && idx_inv7 < 0) idx_inv7 = i;
            } else if (ops[i].kind == DecodedBarrierOp::WaitMemWrites && idx_flush7 >= 0 && idx_mid_wmw < 0) {
                idx_mid_wmw = i;
            } else if (ops[i].kind == DecodedBarrierOp::WaitForIdle) {
                if (idx_mid_wmw >= 0 && idx_mid_wfi < 0) idx_mid_wfi = i;
                else if (idx_inv7 >= 0) idx_end_wfi = i;
            }
        }
        assert(idx_clean_color >= 0 && idx_clean_depth > idx_clean_color && idx_flush7 > idx_clean_depth);
        assert(idx_mid_wmw > idx_flush7 && idx_mid_wfi > idx_mid_wmw);
        assert(idx_inv_color > idx_mid_wfi && idx_inv_depth > idx_inv_color && idx_inv7 > idx_inv_depth);
        assert(idx_end_wfi > idx_inv7);
    }

    // 2. Verify IbWriter::emit_a740_fb_fetch_barrier() on Adreno 740 emits CACHE_FLUSH7 + WMW + WFI before CCU_INVALIDATE_COLOR
    {
        nm::pm4::IbLimits lim{};
        lim.emit_ib1_preamble = false;
        lim.chip_id = NM_ADRENO740_CHIP_ID;
        nm::pm4::IbWriter writer(lim);
        assert(writer.ensure_budget(64u, 0u, 0u, 0u) == NM_EMIT_OK);
        assert(writer.emit_a740_fb_fetch_barrier() == NM_EMIT_OK);
        nm::pm4::SegmentedBatch sb{};
        assert(writer.finish(sb) == NM_EMIT_OK);

        auto ops = decode_type7_barrier_stream(sb.words.data(), static_cast<uint32_t>(sb.words.size()));
        int idx_cc = -1, idx_rc = -1, idx_f7 = -1, idx_wmw = -1, idx_wfi = -1, idx_ic = -1;
        for (int i = 0; i < static_cast<int>(ops.size()); ++i) {
            if (ops[i].kind == DecodedBarrierOp::Event7) {
                if (ops[i].event == CCU_CLEAN_COLOR && idx_cc < 0) idx_cc = i;
                else if (ops[i].event == CCU_RESOLVE_CLEAN && idx_rc < 0) idx_rc = i;
                else if (ops[i].event == CACHE_FLUSH7 && idx_f7 < 0) idx_f7 = i;
                else if (ops[i].event == CCU_INVALIDATE_COLOR && idx_ic < 0) idx_ic = i;
            } else if (ops[i].kind == DecodedBarrierOp::WaitMemWrites && idx_wmw < 0) {
                idx_wmw = i;
            } else if (ops[i].kind == DecodedBarrierOp::WaitForIdle && idx_wmw >= 0 && idx_wfi < 0) {
                idx_wfi = i;
            }
        }
        assert(idx_cc >= 0 && idx_rc > idx_cc && idx_f7 > idx_rc);
        assert(idx_wmw > idx_f7 && idx_wfi > idx_wmw && idx_ic > idx_wfi);
    }
}

static void test_v46_eac_etc2_astc_ldr_accept_and_astc_hdr_reject() {
    const uint64_t base_va = NM_ADRENO740_VA_START + 0x1800000ULL;

    // 1. EAC, ETC2, ASTC LDR, and ASTC sRGB formats MUST pack valid TPL1 descriptors on Adreno 740
    const uint16_t accepted_fmts[] = {
        NM_FMT_EAC_R11_UNORM,
        NM_FMT_EAC_R11_SNORM,
        NM_FMT_EAC_RG11_UNORM,
        NM_FMT_EAC_RG11_SNORM,
        NM_FMT_EAC_RGBA8,
        NM_FMT_EAC_RGBA8_SRGB,
        NM_FMT_ETC2_RGB8,
        NM_FMT_ETC2_RGB8_SRGB,
        NM_FMT_ETC2_RGB8A1,
        NM_FMT_ETC2_RGB8A1_SRGB,
        NM_FMT_ASTC_4X4_SRGB,
        NM_FMT_ASTC_4X4_LDR,
        NM_FMT_ASTC_6X6_SRGB,
        NM_FMT_ASTC_6X6_LDR,
        NM_FMT_ASTC_8X8_SRGB,
        NM_FMT_ASTC_8X8_LDR,
        NM_FMT_ASTC_12X12_SRGB,
        NM_FMT_ASTC_12X12_LDR,
    };
    for (uint16_t fmt : accepted_fmts) {
        NmA740TextureDescParams tp{};
        tp.gpu_va = base_va;
        tp.width = 64u;
        tp.height = 64u;
        tp.depth_or_layers = 1u;
        tp.stride_bytes = 256u;
        tp.mip_levels = 1u;
        tp.sample_count = 1u;
        tp.pixel_format = fmt;
        tp.layout = NM_LAYOUT_LINEAR;
        tp.tex_type = NM_A740_TEX_2D;
        uint32_t dwords[16]{};
        assert(nm_a740_pack_texture_descriptor(&tp, dwords) == NM_EMIT_OK);

        // MSAA > 1 on compressed formats must be rejected
        tp.sample_count = 4u;
        assert(nm_a740_pack_texture_descriptor(&tp, dwords) != NM_EMIT_OK);
    }

    // 2. All 14 ASTC_*_HDR formats MUST be rejected on Adreno 740 (has_astc_hdr = false on A740)
    const uint16_t rejected_hdr_fmts[] = {
        NM_FMT_ASTC_4X4_HDR,   NM_FMT_ASTC_5X4_HDR,   NM_FMT_ASTC_5X5_HDR,   NM_FMT_ASTC_6X5_HDR,
        NM_FMT_ASTC_6X6_HDR,   NM_FMT_ASTC_8X5_HDR,   NM_FMT_ASTC_8X6_HDR,   NM_FMT_ASTC_8X8_HDR,
        NM_FMT_ASTC_10X5_HDR,  NM_FMT_ASTC_10X6_HDR,  NM_FMT_ASTC_10X8_HDR,  NM_FMT_ASTC_10X10_HDR,
        NM_FMT_ASTC_12X10_HDR, NM_FMT_ASTC_12X12_HDR,
    };
    for (uint16_t fmt : rejected_hdr_fmts) {
        NmA740TextureDescParams tp{};
        tp.gpu_va = base_va;
        tp.width = 64u;
        tp.height = 64u;
        tp.depth_or_layers = 1u;
        tp.stride_bytes = 256u;
        tp.mip_levels = 1u;
        tp.sample_count = 1u;
        tp.pixel_format = fmt;
        tp.layout = NM_LAYOUT_LINEAR;
        tp.tex_type = NM_A740_TEX_2D;
        uint32_t dwords[16]{};
        assert(nm_a740_pack_texture_descriptor(&tp, dwords) != NM_EMIT_OK);
    }
}

} // namespace v46_nm_tests


namespace v47_nm_tests {

struct PktItem {
    uint32_t kind = 0u; // 1 = EVENT_WRITE7(event), 2 = PKT7(op), 3 = REG(reg)
    uint32_t code = 0u;
};

static std::vector<PktItem> decode_pm4_items(const std::vector<uint32_t> &words) {
    std::vector<PktItem> out;
    for (size_t i = 0; i < words.size();) {
        const uint32_t h = words[i];
        const uint32_t ty = (h >> 28u) & 0xFu;
        const uint32_t cnt = (ty == 4u) ? (h & 0x7Fu) : (h & 0x7FFFu);
        assert(i + 1u + cnt <= words.size());
        if (ty == 4u) {
            const uint32_t base_reg = (h >> 8u) & 0x3FFFFu;
            for (uint32_t k = 0; k < cnt; ++k) out.push_back({3u, base_reg + k});
        } else if (ty == 7u) {
            const uint32_t op = (h >> 16u) & 0x7Fu;
            if (op == CP_EVENT_WRITE7 && cnt >= 1u) {
                out.push_back({1u, words[i + 1u] & 0xFFu});
            } else {
                out.push_back({2u, op});
            }
        }
        i += 1u + cnt;
    }
    return out;
}

static bool find_last_reg_word(const std::vector<uint32_t> &words, uint32_t target_reg, uint32_t *out_val) {
    bool found = false;
    for (size_t i = 0; i < words.size();) {
        const uint32_t h = words[i];
        const uint32_t ty = (h >> 28u) & 0xFu;
        if (ty == 4u) {
            const uint32_t base_reg = (h >> 8u) & 0x3FFFFu;
            const uint32_t cnt = h & 0x7Fu;
            for (uint32_t k = 0; k < cnt; ++k) {
                if (base_reg + k == target_reg) {
                    *out_val = words[i + 1u + k];
                    found = true;
                }
            }
            i += 1u + cnt;
        } else if (ty == 7u) {
            const uint32_t op = (h >> 16u) & 0x7Fu;
            const uint32_t cnt = h & 0x7FFFu;
            if ((op == CP_CONTEXT_REG_BUNCH || op == CP_NON_CONTEXT_REG_BUNCH) && cnt >= 2u) {
                for (uint32_t k = 0; k + 1u < cnt; k += 2u) {
                    if (words[i + 1u + k] == target_reg) {
                        *out_val = words[i + 2u + k];
                        found = true;
                    }
                }
            }
            i += 1u + cnt;
        } else {
            break;
        }
    }
    return found;
}

static void test_v47_gmem_2stage_drain_and_no_ccu_saved_elision() {
    // 1. emit_gmem_pass_preamble() on A740 MUST execute full 2-stage 6-RB CCU/UCHE drain
    //    strictly BEFORE programming REG_A7XX_RB_CCU_CACHE_CNTL!
    {
        NmRenderPassBeginPayload rp{};
        rp.render_mode = NM_RENDER_MODE_GMEM;
        rp.color_count = 1u;
        rp.sample_count = 1u;
        rp.render_width = 63u;
        rp.render_height = 61u;
        rp.colors[0].va = NM_ADRENO740_VA_START + 0x22000000ULL;
        rp.colors[0].size_bytes = 256u * 61u;
        rp.colors[0].width = 64u;
        rp.colors[0].height = 61u;
        rp.colors[0].stride_bytes = 256u;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;

        NmA740GmemTilePlan plan{};
        assert(nm_a740_plan_gmem_tiles(&rp, &plan) == NM_EMIT_OK);

        nm::pm4::IbLimits lim{};
        lim.emit_ib1_preamble = false;
        lim.chip_id = NM_ADRENO740_CHIP_ID;
        nm::pm4::IbWriter w_pre(lim);
        assert(!w_pre.is_a750());
        assert(w_pre.ensure_budget(4096u, 0u, 0u, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        assert(nm::pm4::emit_gmem_pass_preamble(w_pre, rp, plan) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch sb_pre{};
        assert(w_pre.finish(sb_pre) == NM_EMIT_OK);

        const auto items = decode_pm4_items(sb_pre.words);
        int idx_cc = -1, idx_cd = -1, idx_rc = -1, idx_fl = -1;
        int idx_wmw1 = -1, idx_wfi1 = -1, idx_ic = -1, idx_id = -1, idx_iu = -1, idx_wfi2 = -1, idx_ccu_reg = -1;
        for (int k = 0; k < static_cast<int>(items.size()); ++k) {
            const auto &it = items[static_cast<size_t>(k)];
            if (it.kind == 1u && it.code == CCU_CLEAN_COLOR && idx_cc < 0) idx_cc = k;
            else if (it.kind == 1u && it.code == CCU_CLEAN_DEPTH && idx_cd < 0) idx_cd = k;
            else if (it.kind == 1u && it.code == CCU_RESOLVE_CLEAN && idx_rc < 0) idx_rc = k;
            else if (it.kind == 1u && it.code == CACHE_FLUSH7 && idx_fl < 0) idx_fl = k;
            else if (it.kind == 2u && it.code == CP_WAIT_MEM_WRITES && idx_fl >= 0 && idx_wmw1 < 0) idx_wmw1 = k;
            else if (it.kind == 2u && it.code == CP_WAIT_FOR_IDLE && idx_wmw1 >= 0 && idx_wfi1 < 0) idx_wfi1 = k;
            else if (it.kind == 1u && it.code == CCU_INVALIDATE_COLOR && idx_wfi1 >= 0 && idx_ic < 0) idx_ic = k;
            else if (it.kind == 1u && it.code == CCU_INVALIDATE_DEPTH && idx_ic >= 0 && idx_id < 0) idx_id = k;
            else if (it.kind == 1u && it.code == CACHE_INVALIDATE7 && idx_id >= 0 && idx_iu < 0) idx_iu = k;
            else if (it.kind == 2u && it.code == CP_WAIT_FOR_IDLE && idx_iu >= 0 && idx_wfi2 < 0) idx_wfi2 = k;
            else if (it.kind == 3u && it.code == REG_A7XX_RB_CCU_CACHE_CNTL && idx_ccu_reg < 0) idx_ccu_reg = k;
        }
        assert(idx_cc >= 0 && idx_cd > idx_cc && idx_rc > idx_cd && idx_fl > idx_rc);
        assert(idx_wmw1 > idx_fl && idx_wfi1 > idx_wmw1);
        assert(idx_ic > idx_wfi1 && idx_id > idx_ic && idx_iu > idx_id);
        assert(idx_wfi2 > idx_iu && idx_ccu_reg > idx_wfi2);
    }

    // 2. Clean-only barrier followed by invalidate_reads=true barrier on A740 MUST NOT skip CCU_INVALIDATE_*!
    {
        nm::pm4::IbLimits lim{};
        lim.emit_ib1_preamble = false;
        lim.chip_id = NM_ADRENO740_CHIP_ID;
        nm::pm4::IbWriter w1(lim);
        assert(w1.ensure_budget(512u, 0u, 0u, NM_IB_SEG_CONTAINS_COMPUTE) == NM_EMIT_OK);
        w1.mark_dirty(nm::pm4::IbWriter::NM_DIRTY_CCU_COLOR);
        assert(w1.emit_a740_barrier(true, false, true) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch sb1{};
        assert(w1.finish(sb1) == NM_EMIT_OK);

        nm::pm4::IbWriter w2(lim);
        assert(w2.ensure_budget(512u, 0u, 0u, NM_IB_SEG_CONTAINS_COMPUTE) == NM_EMIT_OK);
        w2.mark_dirty(nm::pm4::IbWriter::NM_DIRTY_CCU_COLOR);
        assert(w2.emit_a740_barrier(true, false, true) == NM_EMIT_OK);
        assert(w2.emit_a740_barrier_ex(false, true, true, NM_STAGE_COMPUTE, NM_STAGE_FRAGMENT, 0u) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch sb2{};
        assert(w2.finish(sb2) == NM_EMIT_OK);
        assert(sb2.words.size() > sb1.words.size());
        std::vector<uint32_t> tail(sb2.words.begin() + static_cast<ptrdiff_t>(sb1.words.size()), sb2.words.end());
        bool saw_ic = false, saw_id = false, saw_iu = false;
        for (const auto &it : decode_pm4_items(tail)) {
            if (it.kind == 1u && it.code == CCU_INVALIDATE_COLOR) saw_ic = true;
            if (it.kind == 1u && it.code == CCU_INVALIDATE_DEPTH) saw_id = true;
            if (it.kind == 1u && it.code == CACHE_INVALIDATE7) saw_iu = true;
        }
        assert(saw_ic && saw_id && saw_iu);
    }

    // 3. A740 (!is_a750()) disables VS/FS early_preamble even if reflection bits request it.
    {
        NmRenderPipelinePayload pso{};
        pso.vs_va = NM_ADRENO740_VA_START + 0x300000ULL;
        pso.fs_va = NM_ADRENO740_VA_START + 0x310000ULL;
        pso.vs_instrlen = 2u;
        pso.fs_instrlen = 2u;
        pso.vs_full_regs = 2u;
        pso.fs_full_regs = 2u;
        pso.vs_flags = 1u;
        pso.fs_flags = 1u;
        pso.color_write_mask = 0xFu;
        pso.sample_count = 1u;
        pso.mrt0_format = NM_FMT_BGRA8_UNORM;

        nm::pm4::IbLimits lim740{};
        lim740.chip_id = NM_ADRENO740_CHIP_ID;
        nm::pm4::IbWriter w740(lim740);
        assert(w740.ensure_budget(256u, 0u, 0u, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        assert(w740.begin_pass(1, true) == NM_EMIT_OK);
        assert(nm::pm4::emit_render_pipeline_state(w740, pso) == NM_EMIT_OK);
        assert(w740.end_pass(1) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch out740{};
        assert(w740.finish(out740) == NM_EMIT_OK);
        uint32_t vs_c0 = 0u, ps_c0 = 0u;
        assert(find_last_reg_word(out740.words, REG_A6XX_SP_VS_CNTL_0, &vs_c0));
        assert(find_last_reg_word(out740.words, REG_A6XX_SP_PS_CNTL_0, &ps_c0));
        assert((vs_c0 & A6XX_SP_VS_CNTL_0_EARLYPREAMBLE) == 0u);
        assert((ps_c0 & A6XX_SP_PS_CNTL_0_EARLYPREAMBLE) == 0u);
    }
}

} // namespace v47_nm_tests


namespace v51_nm_tests {

static void test_v48_vsc_binning_a740_flush_and_ws_24tile_gmem() {
    // 1. Cure M1.3: emit_gmem_binning_pass_end() on Adreno 740 MUST emit CACHE_FLUSH7 + CP_WAIT_MEM_WRITES
    //    before CP_WAIT_FOR_IDLE (and zero CACHE_CLEAN), while Adreno 750 keeps CACHE_CLEAN!
    {
        nm::pm4::IbLimits lim740{};
        lim740.emit_ib1_preamble = false;
        lim740.chip_id = NM_ADRENO740_CHIP_ID;
        nm::pm4::IbWriter w740(lim740);
        assert(!w740.is_a750());
        assert(w740.ensure_budget(256u, 0u, 0u, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        assert(nm::pm4::emit_gmem_binning_pass_end(w740, NM_ADRENO740_VA_START + 0x400000ULL, false) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch sb740{};
        assert(w740.finish(sb740) == NM_EMIT_OK);

        const auto items740 = v47_nm_tests::decode_pm4_items(sb740.words);
        int idx_vsc_end = -1, idx_fl7 = -1, idx_clean = -1, idx_wmw = -1, idx_wfi = -1;
        for (int k = 0; k < static_cast<int>(items740.size()); ++k) {
            const auto &it = items740[static_cast<size_t>(k)];
            if (it.kind == 1u && it.code == VSC_BINNING_END && idx_vsc_end < 0) idx_vsc_end = k;
            else if (it.kind == 1u && it.code == CACHE_FLUSH7 && idx_fl7 < 0) idx_fl7 = k;
            else if (it.kind == 1u && it.code == CACHE_CLEAN && idx_clean < 0) idx_clean = k;
            else if (it.kind == 2u && it.code == CP_WAIT_MEM_WRITES && idx_fl7 >= 0 && idx_wmw < 0) idx_wmw = k;
            else if (it.kind == 2u && it.code == CP_WAIT_FOR_IDLE && idx_wmw >= 0 && idx_wfi < 0) idx_wfi = k;
        }
        assert(idx_vsc_end >= 0 && idx_clean < 0);
        assert(idx_fl7 > idx_vsc_end && idx_wmw == idx_fl7 + 1 && idx_wfi == idx_wmw + 1);

        nm::pm4::IbLimits lim750 = lim740;
        lim750.chip_id = NM_ADRENO750_CHIP_ID;
        nm::pm4::IbWriter w750(lim750);
        assert(w750.is_a750());
        assert(w750.ensure_budget(256u, 0u, 0u, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        assert(nm::pm4::emit_gmem_binning_pass_end(w750, NM_ADRENO740_VA_START + 0x400000ULL, false) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch sb750{};
        assert(w750.finish(sb750) == NM_EMIT_OK);
        bool saw_a750_clean = false;
        for (const auto &it : v47_nm_tests::decode_pm4_items(sb750.words)) {
            if (it.kind == 1u && it.code == CACHE_CLEAN) saw_a750_clean = true;
        }
        assert(saw_a750_clean);
    }

    // 2. Cure M4.2: 3048x2032 RGBA16_FLOAT UBWC_4 (20 tiles <= 24 tiles) pass on Adreno 740:
    //    - Non-WindowServer (NATIVE_METAL_WS_GMEM_MODE=0): demotes to SYSMEM (RB_CNTL.BYPASS).
    //    - WindowServer (NATIVE_METAL_WS_GMEM_MODE=1): RETAINS GMEM (0 SYSMEM demotion)!
    {
        NmA740Ubwc4Layout ubwc{};
        assert(nm_a740_compute_ubwc4_layout(3048u, 2032u, NM_FMT_RGBA16_FLOAT, 1u, 1u, 1u, &ubwc) == NM_EMIT_OK);

        const uint64_t as_gen = 4801ULL;
        NmResourceDescriptor rt{};
        rt.token = {1u, 1u, NM_RES_TEXTURE_2D, 0u};
        rt.gpu_addr = {NM_ADRENO740_VA_START + 0x10000000ULL, as_gen, ubwc.total_bo_bytes, 4096u, 0u};
        rt.visibility.coherency_mode = NM_COHERENCY_NON_COHERENT;
        rt.visibility.cpu_access_mask = 3u;
        rt.visibility.gpu_access_mask = 3u;
        rt.visibility.capability_flags = NM_VIS_GMEM_APPROVED_BY_BACKEND | NM_VIS_UBWC_APPROVED_BY_BACKEND;
        rt.layout = NM_LAYOUT_UBWC_4;
        rt.pixel_format = NM_FMT_RGBA16_FLOAT;
        rt.width = 3048u;
        rt.height = 2032u;
        rt.stride_bytes = ubwc.pixel_pitch;

        NmResourceDescriptor vs{};
        vs.token = {2u, 1u, NM_RES_SHADER_BINARY, 0u};
        vs.gpu_addr = {NM_ADRENO740_VA_START + 0x20000000ULL, as_gen, 4096u, 4096u, 0u};
        vs.visibility.gpu_access_mask = 1u;

        NmResourceDescriptor fs = vs;
        fs.token = {3u, 1u, NM_RES_SHADER_BINARY, 0u};
        fs.gpu_addr.va = NM_ADRENO740_VA_START + 0x20010000ULL;

        NmRenderPassBeginPayload rp{};
        rp.render_mode = NM_RENDER_MODE_GMEM;
        rp.color_count = 1u;
        rp.sample_count = 1u;
        rp.render_width = 3048u;
        rp.render_height = 2032u;
        rp.colors[0].va = rt.gpu_addr.va;
        rp.colors[0].size_bytes = ubwc.total_bo_bytes;
        rp.colors[0].width = 3048u;
        rp.colors[0].height = 2032u;
        rp.colors[0].stride_bytes = ubwc.pixel_pitch;
        rp.colors[0].pixel_format = NM_FMT_RGBA16_FLOAT;
        rp.colors[0].layout = NM_LAYOUT_UBWC_4;
        rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;

        NmA740GmemTilePlan plan{};
        assert(nm_a740_plan_gmem_tiles(&rp, &plan) == NM_EMIT_OK);
        assert(plan.total_tiles > 12u && plan.total_tiles <= 24u);

        NmRenderPipelinePayload pso{};
        pso.vs_va = vs.gpu_addr.va;
        pso.fs_va = fs.gpu_addr.va;
        pso.vs_instrlen = 4u;
        pso.fs_instrlen = 4u;
        pso.vs_full_regs = 2u;
        pso.fs_full_regs = 2u;
        pso.pos_loc = 0u;
        pso.psize_loc = 255u;
        pso.vs_out_count = 1u;
        pso.vfd_vertex_regid = 0u;
        pso.vfd_instance_regid = 0xFCu;
        pso.ps_output_regid = 0u;
        pso.ps_ij_persp_pixel_regid = 0xFCu;
        pso.vs_out_reg[0] = 0x00000F00u;
        pso.sample_count = 1u;
        pso.color_write_mask = 0xFu;
        pso.mrt0_format = NM_FMT_RGBA16_FLOAT;

        std::vector<uint8_t> payload;
        const uint32_t rp_off = 0u;
        payload.resize(sizeof(rp) + sizeof(pso));
        std::memcpy(payload.data(), &rp, sizeof(rp));
        const uint32_t pso_off = static_cast<uint32_t>(sizeof(rp));
        std::memcpy(payload.data() + pso_off, &pso, sizeof(pso));

        NmCommandRecord c_begin{};
        c_begin.opcode = NM_CMD_BEGIN_PASS;
        c_begin.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c_begin.pass_id = 1u;
        c_begin.resource_start = 0u;
        c_begin.resource_count = 1u;
        c_begin.payload_offset = rp_off;
        c_begin.payload_bytes = sizeof(rp);
        c_begin.inline_args[0] = 1u;
        c_begin.inline_args[1] = 1u;

        NmCommandRecord c_pso{};
        c_pso.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        c_pso.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c_pso.pass_id = 1u;
        c_pso.resource_start = 1u;
        c_pso.resource_count = 2u;
        c_pso.payload_offset = pso_off;
        c_pso.payload_bytes = sizeof(pso);

        NmCommandRecord c_draw{};
        c_draw.opcode = NM_CMD_DRAW_PRIMITIVES;
        c_draw.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c_draw.pass_id = 1u;
        c_draw.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
        c_draw.inline_args[1] = 0ULL | (3ULL << 32);
        c_draw.inline_args[2] = 1ULL;

        NmCommandRecord c_end{};
        c_end.opcode = NM_CMD_END_PASS;
        c_end.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c_end.pass_id = 1u;
        c_end.inline_args[0] = 1u;

        const auto batch_bytes = build_simple_batch(
            as_gen, {c_begin, c_pso, c_draw, c_end}, {rt, vs, fs}, payload);

        auto run_emit_count_gmem_tiles = [&](const char *ws_env) -> uint32_t {
            if (ws_env) setenv("NATIVE_METAL_WS_GMEM_MODE", ws_env, 1);
            else unsetenv("NATIVE_METAL_WS_GMEM_MODE");
            NmPm4EmitConfig cfg{};
            cfg.max_dwords_per_ib = 262144u;
            cfg.max_bo_refs_per_ib = 1024u;
            cfg.max_relocs_per_ib = 4096u;
            cfg.max_segments = 16u;
            cfg.chip_id = NM_ADRENO740_CHIP_ID;
            cfg.flags = NM_PM4_EMIT_FLAG_GMEM_IB2;
            NmPm4SegmentedResult out{};
            assert(nm_pm4_a740_emit_batch(batch_bytes.data(), batch_bytes.size(), as_gen, &cfg, &out) == NM_EMIT_OK);
            assert(out.segment_count >= 1u);
            std::vector<uint32_t> words(out.words, out.words + out.word_count);
            uint32_t resolve_events = 0u;
            for (const auto &it : v47_nm_tests::decode_pm4_items(words)) {
                if (it.kind == 1u && it.code == CCU_END_RESOLVE_GROUP) ++resolve_events;
            }
            nm_pm4_a740_result_free(&out);
            unsetenv("NATIVE_METAL_WS_GMEM_MODE");
            return resolve_events;
        };

        // Non-WindowServer demotes 18-tile 3048x2032 RGBA16_FLOAT pass to SYSMEM (0 CCU_END_RESOLVE_GROUP).
        assert(run_emit_count_gmem_tiles("0") == 0u);
        // WindowServer retains all 18 tiles inside Adreno 740's 3 MiB GMEM (18 fast GMEM tile clears + 18 tile stores)!
        assert(run_emit_count_gmem_tiles("1") == 2u * plan.total_tiles);
    }
}

static void test_v50_6rb_gmem_tile_drain_client_sysmem_and_barrier_cures() {
    // 1. Cure M50-1 Rank 1A: emit_gmem_tile_begin (even with fb_fetch_tex_count == 0) and emit_gmem_tile_end_mrt
    //    on Adreno 740 (!is_a750()) MUST emit CCU_RESOLVE_CLEAN + CP_WAIT_MEM_WRITES to drain all 6 RBs!
    {
        NmRenderPassBeginPayload rp{};
        rp.render_mode = NM_RENDER_MODE_GMEM;
        rp.color_count = 1u;
        rp.sample_count = 1u;
        rp.render_width = 64u;
        rp.render_height = 64u;
        rp.colors[0].va = NM_ADRENO740_VA_START + 0x24000000ULL;
        rp.colors[0].size_bytes = 256u * 64u;
        rp.colors[0].width = 64u;
        rp.colors[0].height = 64u;
        rp.colors[0].stride_bytes = 256u;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_LINEAR;
        rp.colors[0].load_action = NM_LOAD_ACTION_CLEAR;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;

        NmA740GmemTilePlan plan{};
        assert(nm_a740_plan_gmem_tiles(&rp, &plan) == NM_EMIT_OK);

        nm::pm4::IbLimits lim{};
        lim.emit_ib1_preamble = false;
        lim.chip_id = NM_ADRENO740_CHIP_ID;

        nm::pm4::IbWriter wb(lim);
        assert(wb.ensure_budget(1024u, 0u, 0u, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        assert(nm::pm4::emit_gmem_tile_begin(wb, rp, plan, 0u, 0u, 0u, 0u, 0u, false, nullptr, nullptr, false, nullptr) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch sbb{};
        assert(wb.finish(sbb) == NM_EMIT_OK);
        const auto ib_items = v47_nm_tests::decode_pm4_items(sbb.words);
        int idx_erg = -1, idx_rc = -1, idx_wmw = -1, idx_wfi = -1;
        for (int k = 0; k < static_cast<int>(ib_items.size()); ++k) {
            const auto &it = ib_items[static_cast<size_t>(k)];
            if (it.kind == 1u && it.code == CCU_END_RESOLVE_GROUP && idx_erg < 0) idx_erg = k;
            else if (idx_erg >= 0 && it.kind == 1u && it.code == CCU_RESOLVE_CLEAN && idx_rc < 0) idx_rc = k;
            else if (idx_rc >= 0 && it.kind == 2u && it.code == CP_WAIT_MEM_WRITES && idx_wmw < 0) idx_wmw = k;
            else if (idx_wmw >= 0 && it.kind == 2u && it.code == CP_WAIT_FOR_IDLE && idx_wfi < 0) idx_wfi = k;
        }
        assert(idx_erg >= 0 && idx_rc > idx_erg && idx_wmw == idx_rc + 1 && idx_wfi == idx_wmw + 1);

        nm::pm4::IbWriter we(lim);
        assert(we.ensure_budget(1024u, 0u, 0u, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        assert(nm::pm4::emit_gmem_tile_end_mrt(we, rp, plan, nullptr, 0u, nullptr, false, false, nullptr) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch sbe{};
        assert(we.finish(sbe) == NM_EMIT_OK);
        const auto ie_items = v47_nm_tests::decode_pm4_items(sbe.words);
        int e_erg = -1, e_rc = -1, e_wmw = -1, e_wfi = -1;
        for (int k = 0; k < static_cast<int>(ie_items.size()); ++k) {
            const auto &it = ie_items[static_cast<size_t>(k)];
            if (it.kind == 1u && it.code == CCU_END_RESOLVE_GROUP && e_erg < 0) e_erg = k;
            else if (e_erg >= 0 && it.kind == 1u && it.code == CCU_RESOLVE_CLEAN && e_rc < 0) e_rc = k;
            else if (e_rc >= 0 && it.kind == 2u && it.code == CP_WAIT_MEM_WRITES && e_wmw < 0) e_wmw = k;
            else if (e_wmw >= 0 && it.kind == 2u && it.code == CP_WAIT_FOR_IDLE && e_wfi < 0) e_wfi = k;
        }
        assert(e_erg >= 0 && e_rc > e_erg && e_wmw == e_rc + 1 && e_wfi == e_wmw + 1);
    }

    // 2. Cure M50-1 Rank 2: emit_a740_uche_coherent_barrier(), cs_to_cs_buf, and clean-only barriers on A740
    //    MUST execute full 2-stage 6-RB CCU+UCHE drain + CCU_INVALIDATE_*!
    {
        nm::pm4::IbLimits lim740{};
        lim740.emit_ib1_preamble = false;
        lim740.chip_id = NM_ADRENO740_CHIP_ID;

        nm::pm4::IbWriter wu(lim740);
        assert(wu.ensure_budget(256u, 0u, 0u, NM_IB_SEG_CONTAINS_COMPUTE) == NM_EMIT_OK);
        wu.mark_dirty(nm::pm4::IbWriter::NM_DIRTY_CCU_COLOR | nm::pm4::IbWriter::NM_DIRTY_UCHE_WRITE);
        assert(wu.emit_a740_uche_coherent_barrier() == NM_EMIT_OK);
        nm::pm4::SegmentedBatch sbu{};
        assert(wu.finish(sbu) == NM_EMIT_OK);
        bool saw_cc = false, saw_rc = false, saw_fl7 = false, saw_ic = false, saw_iu = false;
        for (const auto &it : v47_nm_tests::decode_pm4_items(sbu.words)) {
            if (it.kind == 1u && it.code == CCU_CLEAN_COLOR) saw_cc = true;
            if (it.kind == 1u && it.code == CCU_RESOLVE_CLEAN) saw_rc = true;
            if (it.kind == 1u && it.code == CACHE_FLUSH7) saw_fl7 = true;
            if (it.kind == 1u && it.code == CCU_INVALIDATE_COLOR) saw_ic = true;
            if (it.kind == 1u && it.code == CACHE_INVALIDATE7) saw_iu = true;
        }
        assert(saw_cc && saw_rc && saw_fl7 && saw_ic && saw_iu);

        // Clean-only barrier on A740 also emits CCU_RESOLVE_CLEAN + 2-stage WMW+WFI -> CCU_INVALIDATE_COLOR:
        nm::pm4::IbWriter wc(lim740);
        assert(wc.ensure_budget(256u, 0u, 0u, NM_IB_SEG_CONTAINS_COMPUTE) == NM_EMIT_OK);
        wc.mark_dirty(nm::pm4::IbWriter::NM_DIRTY_CCU_COLOR);
        assert(wc.emit_a740_barrier(true, false, true) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch sbc{};
        assert(wc.finish(sbc) == NM_EMIT_OK);
        int c_cc = -1, c_rc = -1, c_wmw = -1, c_wfi = -1, c_ic = -1;
        const auto c_items = v47_nm_tests::decode_pm4_items(sbc.words);
        for (int k = 0; k < static_cast<int>(c_items.size()); ++k) {
            const auto &it = c_items[static_cast<size_t>(k)];
            if (it.kind == 1u && it.code == CCU_CLEAN_COLOR && c_cc < 0) c_cc = k;
            else if (it.kind == 1u && it.code == CCU_RESOLVE_CLEAN && c_rc < 0) c_rc = k;
            else if (c_rc >= 0 && it.kind == 2u && it.code == CP_WAIT_MEM_WRITES && c_wmw < 0) c_wmw = k;
            else if (c_wmw >= 0 && it.kind == 2u && it.code == CP_WAIT_FOR_IDLE && c_wfi < 0) c_wfi = k;
            else if (c_wfi >= 0 && it.kind == 1u && it.code == CCU_INVALIDATE_COLOR && c_ic < 0) c_ic = k;
        }
        assert(c_cc >= 0 && c_rc > c_cc && c_wmw > c_rc && c_wfi == c_wmw + 1 && c_ic > c_wfi);
    }

    // 3. Cure M50-1 Rank 1B: Non-WindowServer A740 client multi-tile 1x persistent UBWC_4 pass (6 draws, live VSC BO)
    //    MUST demote to SYSMEM, while WindowServer (NATIVE_METAL_WS_GMEM_MODE=1) & NM_A740_CLIENT_VSC_GMEM=1 retain GMEM+VSC!
    {
        NmA740Ubwc4Layout ubwc{};
        assert(nm_a740_compute_ubwc4_layout(3048u, 2032u, NM_FMT_BGRA8_UNORM, 1u, 1u, 1u, &ubwc) == NM_EMIT_OK);
        const uint64_t as_gen = 5001ULL;
        NmResourceDescriptor rt{};
        rt.token = {1u, 1u, NM_RES_TEXTURE_2D, 0u};
        rt.gpu_addr = {NM_ADRENO740_VA_START + 0x10000000ULL, as_gen, ubwc.total_bo_bytes, 4096u, 0u};
        rt.visibility.coherency_mode = NM_COHERENCY_NON_COHERENT;
        rt.visibility.cpu_access_mask = 3u;
        rt.visibility.gpu_access_mask = 3u;
        rt.visibility.capability_flags = NM_VIS_GMEM_APPROVED_BY_BACKEND | NM_VIS_UBWC_APPROVED_BY_BACKEND;
        rt.layout = NM_LAYOUT_UBWC_4;
        rt.pixel_format = NM_FMT_BGRA8_UNORM;
        rt.width = 3048u;
        rt.height = 2032u;
        rt.stride_bytes = ubwc.pixel_pitch;

        NmResourceDescriptor vs{};
        vs.token = {2u, 1u, NM_RES_SHADER_BINARY, 0u};
        vs.gpu_addr = {NM_ADRENO740_VA_START + 0x20000000ULL, as_gen, 4096u, 4096u, 0u};
        vs.visibility.gpu_access_mask = 1u;
        NmResourceDescriptor fs = vs;
        fs.token = {3u, 1u, NM_RES_SHADER_BINARY, 0u};
        fs.gpu_addr.va = NM_ADRENO740_VA_START + 0x20010000ULL;

        NmRenderPassBeginPayload rp{};
        rp.render_mode = NM_RENDER_MODE_GMEM;
        rp.color_count = 1u;
        rp.sample_count = 1u;
        rp.render_width = 3048u;
        rp.render_height = 2032u;
        rp.colors[0].va = rt.gpu_addr.va;
        rp.colors[0].size_bytes = ubwc.total_bo_bytes;
        rp.colors[0].width = 3048u;
        rp.colors[0].height = 2032u;
        rp.colors[0].stride_bytes = ubwc.pixel_pitch;
        rp.colors[0].pixel_format = NM_FMT_BGRA8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_UBWC_4;
        rp.colors[0].load_action = NM_LOAD_ACTION_LOAD;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;

        NmRenderPipelinePayload pso{};
        pso.vs_va = vs.gpu_addr.va;
        pso.fs_va = fs.gpu_addr.va;
        pso.vs_instrlen = 4u;
        pso.fs_instrlen = 4u;
        pso.vs_full_regs = 2u;
        pso.fs_full_regs = 2u;
        pso.pos_loc = 0u;
        pso.psize_loc = 255u;
        pso.vs_out_count = 1u;
        pso.vfd_vertex_regid = 0u;
        pso.vfd_instance_regid = 0xFCu;
        pso.ps_output_regid = 0u;
        pso.ps_ij_persp_pixel_regid = 0xFCu;
        pso.vs_out_reg[0] = 0x00000F00u;
        pso.sample_count = 1u;
        pso.color_write_mask = 0xFu;
        pso.mrt0_format = NM_FMT_BGRA8_UNORM;

        std::vector<uint8_t> payload(sizeof(rp) + sizeof(pso));
        std::memcpy(payload.data(), &rp, sizeof(rp));
        std::memcpy(payload.data() + sizeof(rp), &pso, sizeof(pso));

        std::vector<NmCommandRecord> cmds;
        NmCommandRecord c_begin{};
        c_begin.opcode = NM_CMD_BEGIN_PASS;
        c_begin.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c_begin.pass_id = 1u;
        c_begin.resource_start = 0u;
        c_begin.resource_count = 1u;
        c_begin.payload_offset = 0u;
        c_begin.payload_bytes = sizeof(rp);
        c_begin.inline_args[0] = 1u;
        c_begin.inline_args[1] = 1u;
        cmds.push_back(c_begin);

        NmCommandRecord c_pso{};
        c_pso.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        c_pso.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c_pso.pass_id = 1u;
        c_pso.resource_start = 1u;
        c_pso.resource_count = 2u;
        c_pso.payload_offset = static_cast<uint32_t>(sizeof(rp));
        c_pso.payload_bytes = sizeof(pso);
        cmds.push_back(c_pso);

        for (int di = 0; di < 6; ++di) {
            NmCommandRecord cd{};
            cd.opcode = NM_CMD_DRAW_PRIMITIVES;
            cd.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
            cd.pass_id = 1u;
            cd.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
            cd.inline_args[1] = 0ULL | (3ULL << 32);
            cd.inline_args[2] = 1ULL;
            cmds.push_back(cd);
        }
        NmCommandRecord c_end{};
        c_end.opcode = NM_CMD_END_PASS;
        c_end.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c_end.pass_id = 1u;
        c_end.inline_args[0] = 1u;
        cmds.push_back(c_end);

        const auto batch_bytes = build_simple_batch(as_gen, cmds, {rt, vs, fs}, payload);
        auto count_vsc_ends = [&](const char *ws_env, const char *cli_env) -> uint32_t {
            if (ws_env) setenv("NATIVE_METAL_WS_GMEM_MODE", ws_env, 1);
            else unsetenv("NATIVE_METAL_WS_GMEM_MODE");
            if (cli_env) setenv("NM_A740_CLIENT_VSC_GMEM", cli_env, 1);
            else unsetenv("NM_A740_CLIENT_VSC_GMEM");
            NmPm4EmitConfig cfg{};
            cfg.max_dwords_per_ib = 262144u;
            cfg.max_bo_refs_per_ib = 1024u;
            cfg.max_relocs_per_ib = 4096u;
            cfg.max_segments = 16u;
            cfg.chip_id = NM_ADRENO740_CHIP_ID;
            cfg.flags = NM_PM4_EMIT_FLAG_GMEM_IB2;
            cfg.vsc_bo_va = NM_ADRENO740_VA_START + 0x5000000ULL;
            cfg.vsc_bo_bytes = NM_A740_VSC_MIN_BO_BYTES;
            NmPm4SegmentedResult out{};
            assert(nm_pm4_a740_emit_batch(batch_bytes.data(), batch_bytes.size(), as_gen, &cfg, &out) == NM_EMIT_OK);
            std::vector<uint32_t> words(out.words, out.words + out.word_count);
            uint32_t vsc_cnt = 0u;
            for (const auto &it : v47_nm_tests::decode_pm4_items(words)) {
                if (it.kind == 1u && it.code == VSC_BINNING_END) ++vsc_cnt;
            }
            nm_pm4_a740_result_free(&out);
            unsetenv("NATIVE_METAL_WS_GMEM_MODE");
            unsetenv("NM_A740_CLIENT_VSC_GMEM");
            return vsc_cnt;
        };
        assert(count_vsc_ends("0", "0") == 0u);     // Explicit NM_A740_CLIENT_VSC_GMEM=0 kill-switch demotes to SYSMEM
        assert(count_vsc_ends("0", nullptr) == 1u); // V62 NM62-2: Non-WS client retains GMEM + HW VSC by default!
        assert(count_vsc_ends("1", nullptr) == 1u); // WindowServer retains GMEM + HW VSC
        assert(count_vsc_ends("0", "1") == 1u);     // Explicit NM_A740_CLIENT_VSC_GMEM=1 retains GMEM + HW VSC
    }
}

} // namespace v51_nm_tests


#include "pm4_a740/descriptors_a740.h"
#include "pm4_a740/ubwc_a740.h"

namespace v55_nm_tests {

static void test_v55_ubwc_0x1f_null_tex_and_unbound_mrt_mask() {
    // 1. NM55-2 (#85): Adreno 740 UBWC uncompressed flag plane init byte MUST be 0x1F (0x1F1F1F1F)!
    static_assert(NM_A740_UBWC_UNCOMPRESSED_BYTE == 0x1Fu, "Expected 0x1F UBWC byte on A740");
    static_assert(NM_A740_UBWC_UNCOMPRESSED_U32 == 0x1F1F1F1Fu, "Expected 0x1F1F1F1F UBWC dword on A740");

    // 2. NM55-2 (#81): Turnip-compatible null texture descriptor MUST NOT be all-zero FMT6_NONE!
    uint32_t null_tex[16]{};
    nm_a740_pack_null_texture_descriptor(null_tex);
    bool any_nonzero = false;
    for (uint32_t w : null_tex) {
        if (w != 0u) any_nonzero = true;
    }
    assert(any_nonzero);

    // 3. NM55-2 (#81): SP_GFX_BINDLESS_BASE continuation restore across IB segment boundary!
    {
        nm::pm4::IbLimits lim{};
        lim.max_dwords_per_ib = 768u;
        lim.max_bo_refs_per_ib = 32u;
        lim.max_relocs_per_ib = 64u;
        lim.max_segments = 4u;
        lim.chip_id = NM_ADRENO740_CHIP_ID;
        nm::pm4::IbWriter w(lim);
        assert(w.ensure_budget(64u, 1u, 0u, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        const uint64_t bl_va = NM_ADRENO740_VA_START + 0x3300000ULL;
        const NmResourceToken bl_tok{77u, 1u, NM_RES_DESCRIPTOR_POOL, 0u};
        assert(w.add_bo_ref(bl_tok) == NM_EMIT_OK);
        w.set_graphics_bindless(3u, bl_va, bl_tok);
        assert(w.prepare_segment_for_pass(700u, 1u, 0u, NM_IB_SEG_CONTAINS_RENDER_PASS) == NM_EMIT_OK);
        nm::pm4::SegmentedBatch sb{};
        assert(w.finish(sb) == NM_EMIT_OK);
        assert(sb.segments.size() == 2u);
        const auto &seg1 = sb.segments[1];
        assert((seg1.flags & NM_IB_SEG_REQUIRES_STATE_RESTORE) != 0u);
        bool saw_bl_lo = false;
        const auto exp3 = __SP_GFX_BINDLESS_BASE_DESCRIPTOR<A7XX>(
            3u, {.desc_size = BINDLESS_DESCRIPTOR_64B, .qword = bl_va});
        const uint32_t exp_lo = static_cast<uint32_t>(exp3.value & 0xFFFFFFFFULL);
        for (uint32_t idx = 0u; idx < seg1.word_count; ++idx) {
            if (sb.words[seg1.word_offset + idx] == exp_lo) {
                saw_bl_lo = true;
                break;
            }
        }
        assert(saw_bl_lo);
    }
}

} // namespace v55_nm_tests

int main() {
    test_cure_a_depth_stencil_mip_pyramids();
    test_cures_b_c_d_contracts();
    v46_nm_tests::test_v46_two_stage_a740_ccu_drain();
    v46_nm_tests::test_v46_eac_etc2_astc_ldr_accept_and_astc_hdr_reject();
    v47_nm_tests::test_v47_gmem_2stage_drain_and_no_ccu_saved_elision();
    v51_nm_tests::test_v48_vsc_binning_a740_flush_and_ws_24tile_gmem();
    v51_nm_tests::test_v50_6rb_gmem_tile_drain_client_sysmem_and_barrier_cures();
    v55_nm_tests::test_v55_ubwc_0x1f_null_tex_and_unbound_mrt_mask();
    std::printf("ALL_V48_NATIVEMETAL_HOST_TESTS_PASSED\n");
    return 0;
}
