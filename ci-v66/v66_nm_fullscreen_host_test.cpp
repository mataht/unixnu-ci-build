// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host behavioral & PM4 IB2 verification suite for V66 NativeMetal (NM66-1a, NM66-1b, NM66-2a,
// NM66-2b, NM66-2c, #144 safe cherry-picks, #145 live UBWC4 publisher protection, #146, #149 H1).

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

#include "native_metal/command_batch.h"
#include "native_metal/resource_contract.h"
#include "pm4_a740/descriptors_a740.h"
#include "pm4_a740/ib_writer.hpp"
#include "pm4_a740/pm4_a740_cabi.h"
#include "pm4_a740/ubwc_a740.h"

namespace {

static NmResourceDescriptor make_res(uint64_t id,
                                     uint16_t kind,
                                     uint64_t va,
                                     uint64_t size,
                                     uint64_t as_gen,
                                     uint16_t fmt = NM_FMT_NONE,
                                     uint32_t w = 0u,
                                     uint32_t h = 0u,
                                     uint32_t stride = 0u,
                                     uint16_t layout = NM_LAYOUT_LINEAR) {
    NmResourceDescriptor d{};
    d.token.id = id;
    d.token.generation = 1u;
    d.token.kind = kind;
    d.gpu_addr.va = va;
    d.gpu_addr.size_bytes = size;
    d.gpu_addr.align_bytes = 4096u;
    d.gpu_addr.address_space_generation = as_gen;
    d.visibility.coherency_mode = NM_COHERENCY_NON_COHERENT;
    d.visibility.capability_flags = NM_VIS_GMEM_APPROVED_BY_BACKEND;
    d.layout = layout;
    d.pixel_format = fmt;
    d.width = w;
    d.height = h;
    d.stride_bytes = stride;
    return d;
}

static std::vector<uint8_t> build_batch_bytes(uint64_t as_gen,
                                              const std::vector<NmCommandRecord> &cmds,
                                              const std::vector<NmResourceDescriptor> &ress,
                                              const std::vector<uint8_t> &payload) {
    NmCommandBatchHeader hdr{};
    hdr.magic = NM_COMMAND_BATCH_MAGIC;
    hdr.abi_major = NM_COMMAND_BATCH_ABI_MAJOR;
    hdr.abi_minor = NM_COMMAND_BATCH_ABI_MINOR;
    hdr.header_bytes = sizeof(NmCommandBatchHeader);
    hdr.feature_bits = 1u;
    hdr.backend_kind = NM_BACKEND_XNU_ADRENO;
    hdr.flags = NM_BATCH_FLAG_RELEASE_NO_SAMPLING | NM_BATCH_FLAG_ALLOW_GMEM_BINNING | NM_BATCH_FLAG_ALLOW_UBWC;
    hdr.address_space_generation = as_gen;
    hdr.batch_id = 6600u;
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

static std::vector<std::pair<uint32_t, uint32_t>> parse_pm4_reg_writes(const uint32_t *words, size_t count) {
    std::vector<std::pair<uint32_t, uint32_t>> out;
    size_t i = 0u;
    while (i < count) {
        const uint32_t hdr = words[i];
        const uint32_t pkt_type = (hdr >> 28u) & 0xFu;
        if (pkt_type == 0x4u) {
            const uint32_t base_reg = (hdr >> 8u) & 0x3FFFFu;
            const uint32_t n = hdr & 0x7Fu;
            if (i + 1u + n > count) break;
            for (uint32_t k = 0u; k < n; ++k) {
                out.emplace_back(base_reg + k, words[i + 1u + k]);
            }
            i += 1u + n;
        } else if (pkt_type == 0x7u) {
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            const uint32_t n = hdr & 0x3FFFu;
            if (i + 1u + n > count) break;
            if (op == CP_CONTEXT_REG_BUNCH) {
                for (uint32_t k = 0u; k + 1u < n; k += 2u) {
                    out.emplace_back(words[i + 1u + k], words[i + 1u + k + 1u]);
                }
            }
            i += 1u + n;
        } else {
            ++i;
        }
    }
    return out;
}

// 1. NM66-1a & NM66-1b: PM4 emitter TILED_6_3 LOAD+STORE SYSMEM + BINNING_PASS FS isolation
static void test_nm66_1a_and_1b_pm4() {
    auto run_tiled63_pass = [](uint32_t w, uint32_t h, uint16_t load_act, uint32_t draws) -> NmPm4PassEmitStats {
        const uint64_t as_gen = 6601ULL;
        NmA740Tiled63Layout t63{};
        assert(nm_a740_compute_tiled63_layout(w, h, NM_FMT_R8_UNORM, 1u, 1u, &t63) == NM_EMIT_OK);
        std::vector<NmResourceDescriptor> ress = {
            make_res(1u, NM_RES_SHADER_BINARY, NM_ADRENO740_VA_START + 0x100000ULL, 0x1000u, as_gen),
            make_res(2u, NM_RES_SHADER_BINARY, NM_ADRENO740_VA_START + 0x110000ULL, 0x1000u, as_gen),
            make_res(3u, NM_RES_TEXTURE_2D, NM_ADRENO740_VA_START + 0x400000ULL, t63.total_bo_bytes,
                     as_gen, NM_FMT_R8_UNORM, w, h, t63.pixel_pitch, NM_LAYOUT_TILED_6_3),
        };
        NmRenderPassBeginPayload rp{};
        rp.render_mode = NM_RENDER_MODE_GMEM;
        rp.render_width = w;
        rp.render_height = h;
        rp.sample_count = 1u;
        rp.color_count = 1u;
        rp.colors[0].va = ress[2].gpu_addr.va;
        rp.colors[0].size_bytes = t63.total_bo_bytes;
        rp.colors[0].width = w;
        rp.colors[0].height = h;
        rp.colors[0].stride_bytes = t63.pixel_pitch;
        rp.colors[0].array_pitch_bytes = t63.layer_size;
        rp.colors[0].pixel_format = NM_FMT_R8_UNORM;
        rp.colors[0].layout = NM_LAYOUT_TILED_6_3;
        rp.colors[0].load_action = load_act;
        rp.colors[0].store_action = NM_STORE_ACTION_STORE;
        rp.colors[0].sample_count = 1u;

        NmRenderPipelinePayload pso{};
        pso.vs_va = ress[0].gpu_addr.va;
        pso.fs_va = ress[1].gpu_addr.va;
        pso.vs_instrlen = 2u;
        pso.fs_instrlen = 2u;
        pso.vs_constlen_vec4s = 8u;
        pso.fs_constlen_vec4s = 4u;
        pso.vs_full_regs = 4u;
        pso.fs_full_regs = 4u;
        pso.vpc_stride = 4u;
        pso.pos_loc = 0u;
        pso.psize_loc = 255u;
        pso.vs_out_count = 1u;
        pso.vfd_vertex_regid = 0xFCu;
        pso.vfd_instance_regid = 0xFCu;
        pso.ps_ij_persp_pixel_regid = 0xFCu;
        pso.ps_output_regid = 0u;
        pso.mrt0_format = NM_FMT_R8_UNORM;
        pso.color_write_mask = 0x1u;
        pso.sample_count = 1u;

        std::vector<uint8_t> pl;
        auto push_p = [&](const void *ptr, size_t n) -> uint32_t {
            while ((pl.size() & 7u) != 0u) pl.push_back(0u);
            const uint32_t off = static_cast<uint32_t>(pl.size());
            pl.resize(off + n);
            std::memcpy(pl.data() + off, ptr, n);
            return off;
        };
        const uint32_t rp_off = push_p(&rp, sizeof(rp));
        const uint32_t pso_off = push_p(&pso, sizeof(pso));

        std::vector<NmCommandRecord> cmds;
        NmCommandRecord c_bp{};
        c_bp.opcode = NM_CMD_BEGIN_PASS;
        c_bp.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c_bp.pass_id = 1u;
        c_bp.resource_start = 2u;
        c_bp.resource_count = 1u;
        c_bp.payload_offset = rp_off;
        c_bp.payload_bytes = static_cast<uint32_t>(sizeof(rp));
        c_bp.inline_args[0] = 1u;
        c_bp.inline_args[1] = 1u;
        cmds.push_back(c_bp);

        NmCommandRecord c_pso{};
        c_pso.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        c_pso.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c_pso.pass_id = 1u;
        c_pso.resource_start = 0u;
        c_pso.resource_count = 2u;
        c_pso.payload_offset = pso_off;
        c_pso.payload_bytes = static_cast<uint32_t>(sizeof(pso));
        cmds.push_back(c_pso);

        for (uint32_t d = 0u; d < draws; ++d) {
            NmCommandRecord c_dr{};
            c_dr.opcode = NM_CMD_DRAW_PRIMITIVES;
            c_dr.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
            c_dr.pass_id = 1u;
            c_dr.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
            c_dr.inline_args[1] = 3ULL << 32u;
            c_dr.inline_args[2] = 1ULL;
            cmds.push_back(c_dr);
        }
        NmCommandRecord c_ep{};
        c_ep.opcode = NM_CMD_END_PASS;
        c_ep.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c_ep.pass_id = 1u;
        c_ep.inline_args[0] = 1u;
        cmds.push_back(c_ep);

        auto batch = build_batch_bytes(as_gen, cmds, ress, pl);
        nm_pm4_a740_reset_pass_emit_stats();
        NmPm4EmitConfig cfg{};
        cfg.max_dwords_per_ib = 65536u;
        cfg.max_bo_refs_per_ib = 256u;
        cfg.max_relocs_per_ib = 1024u;
        cfg.max_segments = 128u;
        cfg.chip_id = NM_ADRENO740_CHIP_ID;
        cfg.flags = NM_PM4_EMIT_FLAG_GMEM_IB2 | NM_PM4_EMIT_FLAG_NO_RELOC_TABLES;
        cfg.vsc_bo_va = NM_ADRENO740_VA_START + 0x09000000ULL;
        cfg.vsc_bo_bytes = NM_A740_VSC_MIN_BO_BYTES;

        NmPm4SegmentedResult res{};
        assert(nm_pm4_a740_emit_batch(batch.data(), batch.size(), as_gen, &cfg, &res) == NM_EMIT_OK);
        nm_pm4_a740_result_free(&res);
        NmPm4PassEmitStats st{};
        nm_pm4_a740_get_pass_emit_stats(&st);
        return st;
    };

    // Skia 2048x2048 R8_UNORM glyph atlas (5 tiles) 1..3-draw TILED_6_3 LOAD+STORE -> direct SYSMEM!
    for (uint32_t d : {1u, 2u, 3u}) {
        const auto s = run_tiled63_pass(2048u, 2048u, NM_LOAD_ACTION_LOAD, d);
        assert(s.sysmem_emitted == 1u && s.gmem_emitted == 0u);
    }
    // 2-tile (2048x768 R8_UNORM) 1..7-draw TILED_6_3 LOAD+STORE -> direct SYSMEM!
    for (uint32_t d : {1u, 4u, 7u}) {
        const auto s = run_tiled63_pass(2048u, 768u, NM_LOAD_ACTION_LOAD, d);
        assert(s.sysmem_emitted == 1u && s.gmem_emitted == 0u);
    }
    // Non-LOAD CLEAR+STORE TILED_6_3 1..3-draw -> GMEM + HW VSC!
    for (uint32_t d : {1u, 2u, 3u}) {
        const auto s = run_tiled63_pass(2048u, 2048u, NM_LOAD_ACTION_CLEAR, d);
        assert(s.gmem_emitted == 1u && s.sysmem_emitted == 0u && s.a740_high_tile_demoted == 0u);
    }

    // Direct IbWriter verification of emit_render_pipeline_state & emit_render_pipeline_state_dynamic
    // with binning_only == true vs false on a dual-source-blend PSO:
    for (int dyn_only = 0; dyn_only <= 1; ++dyn_only) {
        for (int bin_mode = 0; bin_mode <= 1; ++bin_mode) {
            nm::pm4::IbLimits lim{};
            lim.max_dwords_per_ib = 8192u;
            lim.max_bo_refs_per_ib = 64u;
            lim.max_relocs_per_ib = 64u;
            lim.max_segments = 4u;
            lim.chip_id = NM_ADRENO740_CHIP_ID;
            lim.emit_ib1_preamble = false;
            nm::pm4::IbWriter w(lim);
            assert(w.ensure_budget(512u, 0u, 0u, 0u) == NM_EMIT_OK);

            NmRenderPipelinePayload pso{};
            pso.vs_va = NM_ADRENO740_VA_START + 0x100000ULL;
            pso.fs_va = NM_ADRENO740_VA_START + 0x110000ULL;
            pso.vs_instrlen = 2u;
            pso.fs_instrlen = 2u;
            pso.vs_constlen_vec4s = 8u;
            pso.fs_constlen_vec4s = 8u;
            pso.vs_full_regs = 4u;
            pso.fs_full_regs = 4u;
            pso.vpc_stride = 4u;
            pso.pos_loc = 0u;
            pso.psize_loc = 255u;
            pso.vs_out_count = 1u;
            pso.vfd_vertex_regid = 0xFCu;
            pso.vfd_instance_regid = 0xFCu;
            pso.ps_ij_persp_pixel_regid = 0xFCu;
            pso.ps_output_regid = 0u;
            pso.mrt0_format = NM_FMT_BGRA8_UNORM;
            pso.color_write_mask = 0xFu;
            pso.blend_enable = 1u;
            pso.src_rgb_factor = NM_BLEND_SRC1_COLOR;
            pso.dst_rgb_factor = NM_BLEND_ONE_MINUS_SRC1_COLOR;
            pso.rgb_blend_op = NM_BLEND_OP_ADD;
            pso.src_alpha_factor = NM_BLEND_ONE;
            pso.dst_alpha_factor = NM_BLEND_ONE_MINUS_SRC1_ALPHA;
            pso.alpha_blend_op = NM_BLEND_OP_ADD;
            pso.sample_count = 1u;

            const bool is_bin = (bin_mode != 0);
            if (dyn_only) {
                assert(nm::pm4::emit_render_pipeline_state_dynamic(w, pso, nullptr, nullptr, nullptr, is_bin) == NM_EMIT_OK);
            } else {
                assert(nm::pm4::emit_render_pipeline_state(w, pso, nullptr, nullptr, nullptr, is_bin) == NM_EMIT_OK);
            }
            nm::pm4::SegmentedBatch sb{};
            assert(w.finish(sb) == NM_EMIT_OK);
            const auto writes = parse_pm4_reg_writes(sb.words.data(), sb.words.size());
            const uint32_t reg_ps_cfg = A6XX_SP_PS_CONFIG(.enabled = false).reg;
            const uint32_t reg_ps_ccfg = SP_PS_CONST_CONFIG(A7XX, .constlen = 0u, .enabled = false).reg;
            const uint32_t reg_ps_out_cntl = A6XX_SP_PS_OUTPUT_CNTL(.dword = 0u).reg;
            const uint32_t en_cfg = A6XX_SP_PS_CONFIG(.enabled = true).value;
            const uint32_t en_ccfg = SP_PS_CONST_CONFIG(A7XX, .constlen = 0u, .enabled = true).value;
            const uint32_t en_dual = A6XX_SP_PS_OUTPUT_CNTL(.dual_color_in_enable = true).value;

            for (const auto &[reg, val] : writes) {
                if (reg == reg_ps_cfg) {
                    if (is_bin) assert((val & en_cfg) == 0u);
                    else assert((val & en_cfg) != 0u);
                } else if (reg == reg_ps_ccfg) {
                    if (is_bin) assert((val & en_ccfg) == 0u && val == 0u);
                    else assert((val & en_ccfg) != 0u);
                } else if (!dyn_only && reg == reg_ps_out_cntl) {
                    if (is_bin) assert(val == 0u);
                    else assert((val & en_dual) != 0u);
                }
            }
        }
    }
    std::printf("PASS [1/4]: NM66-1a (<12-draw TILED_6_3 LOAD+STORE SYSMEM) & NM66-1b (BINNING_PASS FS SP_PS_CONFIG==0)\n");
}

// 2. NM66-2a + #145: WebKit::IOSurfacePool Volatile idle grace & live UBWC4 publisher protection
enum class SimPurgeState : uint32_t { NonVolatile = 0, Volatile = 1, Empty = 2 };

struct SimRoot {
    uint32_t id = 0u;
    uint64_t idle_since_ns = 0ULL;
    uint64_t pin_bytes = 0ULL;
    SimPurgeState purge = SimPurgeState::NonVolatile;
    bool has_ext_owner = true;
    bool is_ubwc_publisher = false;
    bool ubwc_unpaired = false;
};

static uint64_t sim_effective_ttl_ns(const SimRoot &r, uint64_t full_ttl_ns, uint64_t grace_ttl_ns) {
    if (r.ubwc_unpaired || r.purge == SimPurgeState::Empty) return 0ULL;
    if (r.purge == SimPurgeState::Volatile) return grace_ttl_ns;
    if (r.has_ext_owner) return full_ttl_ns;
    return (r.id != 0u) ? grace_ttl_ns : 0ULL;
}

static bool sim_is_live_publisher(const SimRoot &r) {
    if (r.ubwc_unpaired || !r.is_ubwc_publisher) return false;
    if (r.purge != SimPurgeState::NonVolatile) return false;
    return r.has_ext_owner;
}

static bool sim_root_expired(const SimRoot &r, uint64_t now_ns, uint64_t full_ttl_ns, uint64_t grace_ttl_ns) {
    if (r.ubwc_unpaired) return true;
    if (sim_is_live_publisher(r)) return false;
    const uint64_t ttl = sim_effective_ttl_ns(r, full_ttl_ns, grace_ttl_ns);
    if (ttl == 0ULL) return true;
    return (now_ns >= r.idle_since_ns) && ((now_ns - r.idle_since_ns) >= ttl);
}

static void test_nm66_2a_and_pr145_iosurface_lru() {
    constexpr uint64_t kFullTtl = 5000ULL * 1000000ULL;
    constexpr uint64_t kGraceTtl = 1500ULL * 1000000ULL;

    SimRoot wk_vol{101u, 1000ULL, 4ULL << 20, SimPurgeState::Volatile, true, false, false};
    assert(sim_effective_ttl_ns(wk_vol, kFullTtl, kGraceTtl) == kGraceTtl);
    assert(!sim_root_expired(wk_vol, 1000ULL + 1000ULL * 1000000ULL, kFullTtl, kGraceTtl));
    assert(sim_root_expired(wk_vol, 1000ULL + 1500ULL * 1000000ULL, kFullTtl, kGraceTtl));

    const auto can_hit_idle = [](const SimRoot &r) { return r.purge == SimPurgeState::NonVolatile; };
    assert(!can_hit_idle(wk_vol));
    wk_vol.purge = SimPurgeState::NonVolatile;
    assert(can_hit_idle(wk_vol));

    SimRoot wk_empty{102u, 1000ULL, 4ULL << 20, SimPurgeState::Empty, true, false, false};
    assert(sim_effective_ttl_ns(wk_empty, kFullTtl, kGraceTtl) == 0ULL);
    assert(sim_root_expired(wk_empty, 1000ULL, kFullTtl, kGraceTtl));

    SimRoot rdp_pub{201u, 1000ULL, 25ULL << 20, SimPurgeState::NonVolatile, true, true, false};
    assert(sim_is_live_publisher(rdp_pub));
    assert(!sim_root_expired(rdp_pub, 1000ULL + 60000ULL * 1000000ULL, kFullTtl, kGraceTtl));
    rdp_pub.has_ext_owner = false;
    assert(!sim_is_live_publisher(rdp_pub));
    assert(sim_root_expired(rdp_pub, 1000ULL + 1600ULL * 1000000ULL, kFullTtl, kGraceTtl));
    std::printf("PASS [2/4]: NM66-2a (WebKit::IOSurfacePool Volatile 1,500 ms grace) & #145 (live UBWC4 publisher survival)\n");
}

// 3. NM66-2b: 24-word sparse Y-plane FNV-1a content fingerprint + 64B-aligned 320B shared-arena CSC slice
static uint64_t compute_ycbcr_24word_fnv1a(const uint8_t *base_ptr,
                                           uint64_t max_bytes,
                                           uint64_t w,
                                           uint64_t h,
                                           uint64_t bpr,
                                           bool is_p010,
                                           bool *out_valid) {
    if (out_valid) *out_valid = false;
    if (!base_ptr || bpr == 0ULL || w == 0ULL || h == 0ULL) return 0ULL;
    const uint64_t row_bytes = w * (is_p010 ? 2ULL : 1ULL);
    const uint64_t eff_row = (row_bytes <= bpr) ? row_bytes : bpr;
    if (eff_row < 16ULL) return 0ULL;
    const uint64_t x0 = ((eff_row / 3ULL) & ~7ULL);
    const uint64_t x1 = (((eff_row * 2ULL) / 3ULL) & ~7ULL);
    uint64_t hash = 14695981039346656037ULL;
    for (uint64_t r = 0ULL; r < 12ULL; ++r) {
        const uint64_t y = (h * (r + 1ULL)) / 13ULL;
        const uint64_t o0 = y * bpr + x0;
        const uint64_t o1 = y * bpr + x1;
        if (o0 + 8ULL > max_bytes || o1 + 8ULL > max_bytes) return 0ULL;
        uint64_t w0 = 0ULL, w1 = 0ULL;
        std::memcpy(&w0, base_ptr + o0, sizeof(w0));
        std::memcpy(&w1, base_ptr + o1, sizeof(w1));
        hash ^= w0;
        hash *= 1099511628211ULL;
        hash ^= w1;
        hash *= 1099511628211ULL;
    }
    if (out_valid) *out_valid = true;
    return hash;
}

static void test_nm66_2b_ycbcr_fnv1a_and_320b_arena_desc() {
    const uint64_t w = 1920ULL, h = 1080ULL, bpr = 1920ULL;
    std::vector<uint8_t> y_plane(bpr * h, 0x10u);
    bool valid1 = false, valid2 = false, valid3 = false;
    const uint64_t h1 = compute_ycbcr_24word_fnv1a(y_plane.data(), y_plane.size(), w, h, bpr, false, &valid1);
    const uint64_t h2 = compute_ycbcr_24word_fnv1a(y_plane.data(), y_plane.size(), w, h, bpr, false, &valid2);
    assert(valid1 && valid2 && h1 == h2 && h1 != 0ULL);

    const uint64_t sample_y = (h * 6ULL) / 13ULL;
    const uint64_t sample_x0 = ((w / 3ULL) & ~7ULL);
    y_plane[sample_y * bpr + sample_x0 + 3ULL] ^= 0x5Au;
    const uint64_t h3 = compute_ycbcr_24word_fnv1a(y_plane.data(), y_plane.size(), w, h, bpr, false, &valid3);
    assert(valid3 && h3 != h1);

    std::vector<uint8_t> shared_desc_arena(4096u, 0xCDu);
    const uint64_t arena_gpu_va = NM_ADRENO740_VA_START + 0x05000000ULL;
    for (uint32_t frame = 0u; frame < 8u; ++frame) {
        const uint64_t slice_off = static_cast<uint64_t>(frame) * 320ULL;
        assert((slice_off & 63ULL) == 0ULL);
        assert(slice_off + 320ULL <= shared_desc_arena.size());
        uint8_t *pool_ptr = shared_desc_arena.data() + slice_off;
        std::memset(pool_ptr, 0, 320u);

        NmA740TextureDescParams tp{};
        tp.gpu_va = NM_ADRENO740_VA_START + 0x06000000ULL;
        tp.plane1_gpu_va = NM_ADRENO740_VA_START + 0x06200000ULL;
        tp.width = 1920u;
        tp.height = 1080u;
        tp.depth_or_layers = 1u;
        tp.stride_bytes = 1920u;
        tp.plane1_stride_bytes = 1920u;
        tp.mip_levels = 1u;
        tp.sample_count = 1u;
        tp.pixel_format = NM_FMT_YCBCR_420V;
        tp.layout = NM_LAYOUT_LINEAR;
        tp.tex_type = NM_A740_TEX_2D;
        tp.chroma_midpoint_x = 1u;
        tp.chroma_midpoint_y = 1u;

        NmA740SamplerDescParams sp{};
        sp.min_filter = NM_A740_FILTER_LINEAR;
        sp.mag_filter = NM_A740_FILTER_LINEAR;
        sp.mip_filter = NM_A740_MIP_NONE;
        sp.max_anisotropy = 1u;
        sp.addr_s = NM_A740_ADDR_CLAMP_TO_EDGE;
        sp.addr_t = NM_A740_ADDR_CLAMP_TO_EDGE;
        sp.addr_r = NM_A740_ADDR_CLAMP_TO_EDGE;
        sp.chroma_linear = 1u;
        sp.lod_max_clamp = 1000.0f;

        const uint64_t slice_va = arena_gpu_va + slice_off;
        assert(nm_a740_pack_texture_descriptor(&tp, reinterpret_cast<uint32_t *>(pool_ptr + 0u)) == NM_EMIT_OK);
        assert(nm_a740_pack_sampler_descriptor(&sp, reinterpret_cast<uint32_t *>(pool_ptr + 64u)) == NM_EMIT_OK);
        assert(nm_a740_pack_buffer_descriptor(NM_ADRENO740_VA_START + 0x07000000ULL, 1920ULL * 1080ULL * 4ULL,
                                              reinterpret_cast<uint32_t *>(pool_ptr + 128u)) == NM_EMIT_OK);
        assert(nm_a740_pack_ubo_descriptor(slice_va + 256ULL, 16ULL,
                                           reinterpret_cast<uint32_t *>(pool_ptr + 192u)) == NM_EMIT_OK);
    }
    std::printf("PASS [3/4]: NM66-2b (24-word Y-plane FNV-1a seed-less change detection & 64B-aligned 320B shared-arena CSC descriptors)\n");
}

// 4. NM66-2c & #149 Hunk 1: Client <=3 vs WS <=2 linear pre-demote & O(1) hoist_first slot table
static void test_nm66_2c_and_pr149_hunk1() {
    auto prefers_sysmem_linear_multi_tile = [](bool is_ws, uint32_t tiles, uint32_t draws) -> bool {
        const uint32_t max_draws = is_ws ? 2u : 3u;
        return (tiles > 1u) && (draws >= 1u) && (draws <= max_draws);
    };
    assert(prefers_sysmem_linear_multi_tile(false, 18u, 2u));
    assert(prefers_sysmem_linear_multi_tile(false, 18u, 3u));
    assert(!prefers_sysmem_linear_multi_tile(false, 18u, 4u));
    assert(prefers_sysmem_linear_multi_tile(true, 18u, 2u));
    assert(!prefers_sysmem_linear_multi_tile(true, 18u, 3u));

    uint16_t hoist_first[256];
    for (size_t i = 0u; i < 256u; ++i) hoist_first[i] = 0xFFFFu;
    struct HoistItem { uint64_t id; uint32_t r; uint32_t w; };
    std::vector<HoistItem> targets;
    auto add_hoist = [&](uint64_t id, uint32_t r, uint32_t w) {
        uint16_t &slot = hoist_first[id & 255ULL];
        if (slot != 0xFFFFu && targets[slot].id == id) {
            targets[slot].r |= r;
            targets[slot].w |= w;
            return;
        }
        for (size_t idx = 0u; idx < targets.size(); ++idx) {
            if (targets[idx].id == id) {
                targets[idx].r |= r;
                targets[idx].w |= w;
                return;
            }
        }
        const size_t idx = targets.size();
        if (slot == 0xFFFFu && idx < 0xFFFFu) slot = static_cast<uint16_t>(idx);
        targets.push_back(HoistItem{id, r, w});
    };
    add_hoist(17ULL, 1u, 0u);
    add_hoist(17ULL, 2u, 4u);
    add_hoist(17ULL + 256ULL, 8u, 0u);
    add_hoist(17ULL + 256ULL, 0u, 16u);
    assert(targets.size() == 2u);
    assert(targets[0].id == 17ULL && targets[0].r == 3u && targets[0].w == 4u);
    assert(targets[1].id == 273ULL && targets[1].r == 8u && targets[1].w == 16u);
    std::printf("PASS [4/4]: NM66-2c (client <=3 / WS <=2 LINEAR Load+Store pre-demote) & #149 Hunk 1 (hoist_first[256])\n");
}

} // namespace

int main() {
    test_nm66_1a_and_1b_pm4();
    test_nm66_2a_and_pr145_iosurface_lru();
    test_nm66_2b_ycbcr_fnv1a_and_320b_arena_desc();
    test_nm66_2c_and_pr149_hunk1();
    std::printf("ALL V66 THREAD 2 NATIVEMETAL HOST TESTS PASSED\n");
    return 0;
}
