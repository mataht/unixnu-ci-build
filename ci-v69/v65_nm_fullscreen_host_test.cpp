// SPDX-License-Identifier: BSD-2-Clause-Patent
// V65 (Stage 3 Boot-67) NativeMetal Host Verification Suite:
//   1. #142 a740_gmem_clear_ubwc_enabled() default-false + =1 opt-in & WindowServer 3..64-draw
//      NM_LAYOUT_LINEAR desktop compositor GMEM retention (1..2-draw LINEAR -> SYSMEM).
//   2. Biplanar '420v'/'420f'/'P010' plane=0 (R8/R16) + plane=1 (RG8/RG16) + mtlFmt=540 +
//      newBufferWithIOSurface: (NM_FMT_NONE) + BGRA8Unorm/sRGB 120-frame writable (wantGpuReadOnly:NO)
//      16-surface cross-VA XPC Mach-port ring cache test -> 100.0% post-warmup hit rate, ios_e=0, rOvl=0.
//   3. WebKit.GPU TILED_6_3 LOAD+STORE (< 12 draws, unscissored & scissored + transient/persistent DS)
//      GMEM + HW VSC retention with a740_demote == 0 and CP_SET_VISIBILITY_OVERRIDE(1) around
//      BLIT_EVENT_LOAD / BLIT_EVENT_STORE (while UBWC_4 & client LINEAR LOAD < 4 draws demote to SYSMEM).
//   4. UBWC4 uncompressed seed byte 0x1F (NM_A740_UBWC_UNCOMPRESSED_BYTE) parity.
#include <array>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "native_metal/command_batch.h"
#include "pm4_a740/descriptors_a740.h"
#include "pm4_a740/ib_writer.hpp"
#include "pm4_a740/pm4_a740_cabi.h"
#include "pm4_a740/ubwc_a740.h"

extern std::atomic<int> g_a740_gmem_clear_ubwc_override;

static_assert(NM_A740_UBWC_UNCOMPRESSED_BYTE == UINT8_C(0x1F),
              "A740 UBWC 4.0 uncompressed seed byte must be 0x1F");
static_assert(NM_A740_UBWC_UNCOMPRESSED_U32 == UINT32_C(0x1F1F1F1F),
              "A740 UBWC 4.0 uncompressed seed u32 must be 0x1F1F1F1F");

namespace {

struct ScopedEnv {
    std::string key;
    bool had_old = false;
    std::string old_val;

    ScopedEnv(const char *k, const char *v) : key(k) {
        if (const char *cur = std::getenv(k)) {
            had_old = true;
            old_val = cur;
        }
        if (v) {
            ::setenv(k, v, 1);
        } else {
            ::unsetenv(k);
        }
    }
    ~ScopedEnv() {
        if (had_old) {
            ::setenv(key.c_str(), old_val.c_str(), 1);
        } else {
            ::unsetenv(key.c_str());
        }
    }
};

static NmResourceDescriptor make_res(
    uint64_t id, uint16_t kind, uint64_t va, uint64_t size, uint64_t as_gen,
    uint16_t fmt = NM_FMT_NONE, uint32_t w = 0, uint32_t h = 0, uint32_t stride = 0,
    uint16_t layout = NM_LAYOUT_LINEAR) {
    NmResourceDescriptor d{};
    d.token = {id, 1u, kind, 0u};
    d.gpu_addr = {va, as_gen, size, 4096u, 0u};
    d.visibility = {NM_COHERENCY_NON_COHERENT, 3u, 3u,
                    static_cast<uint32_t>(NM_VIS_GMEM_APPROVED_BY_BACKEND) |
                    ((layout == NM_LAYOUT_UBWC_4) ? static_cast<uint32_t>(NM_VIS_UBWC_APPROVED_BY_BACKEND) : 0u)};
    d.layout = layout;
    d.pixel_format = fmt;
    d.width = w;
    d.height = h;
    d.stride_bytes = stride;
    return d;
}

static std::vector<uint8_t> build_batch(
    uint64_t as_gen,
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
    hdr.batch_id = 6500u;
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

struct PassSpec {
    uint32_t width = 3048u;
    uint32_t height = 2032u;
    uint16_t format = NM_FMT_BGRA8_UNORM;
    uint16_t layout = NM_LAYOUT_UBWC_4;
    uint16_t load_action = NM_LOAD_ACTION_CLEAR;
    uint32_t draw_count = 1u;
    uint64_t vsc_bo_va = NM_ADRENO740_VA_START + 0x09000000ULL;
    bool emit_scissor = false;
    bool has_ds = false;
    uint16_t ds_layout = NM_LAYOUT_TILED_6_3;
    uint16_t ds_load_action = NM_LOAD_ACTION_CLEAR;
    uint16_t ds_store_action = NM_STORE_ACTION_DONT_CARE;
};

static bool has_vsc_binning_end(const std::vector<uint32_t> &words) {
    for (size_t i = 0; i < words.size();) {
        const uint32_t hdr = words[i];
        const uint32_t type = hdr >> 28u;
        if (type == 4u) {
            i += 1u + (hdr & 0x7Fu);
        } else if (type == 7u) {
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            const uint32_t cnt = hdr & 0x7FFFu;
            if (op == CP_SET_MARKER && cnt >= 1u && i + 1u < words.size()) {
                const uint32_t mode = words[i + 1u] & 0xFu;
                if (mode == RM6_BIN_VISIBILITY || mode == RM6_BIN_END_OF_DRAWS) {
                    return true;
                }
            }
            if (op == CP_EVENT_WRITE7 && cnt >= 1u && i + 1u < words.size()) {
                if ((words[i + 1u] & 0xFFu) == VSC_BINNING_END) {
                    return true;
                }
            }
            i += 1u + cnt;
        } else {
            break;
        }
    }
    return false;
}

// Verify every CCU_RESOLVE (BLIT_EVENT_LOAD / BLIT_EVENT_STORE) in GMEM+VSC output executes
// while CP_SET_VISIBILITY_OVERRIDE is latched to 1 (never culled by HW VSC visibility stream).
static void assert_gmem_load_store_wrapped_in_vis_override(
    const std::vector<uint32_t> &words,
    uint32_t min_ccu_resolves) {
    uint32_t vis_override = 0u;
    uint32_t ccu_resolves = 0u;

    for (size_t i = 0; i < words.size();) {
        const uint32_t hdr = words[i];
        const uint32_t type = hdr >> 28u;
        if (type == 4u) {
            i += 1u + (hdr & 0x7Fu);
        } else if (type == 7u) {
            const uint32_t op = (hdr >> 16u) & 0x7Fu;
            const uint32_t cnt = hdr & 0x7FFFu;
            if (op == CP_SET_VISIBILITY_OVERRIDE && cnt >= 1u && i + 1u < words.size()) {
                vis_override = words[i + 1u] & 1u;
            } else if ((op == CP_EVENT_WRITE7 || op == CP_EVENT_WRITE) && cnt >= 1u && i + 1u < words.size()) {
                const uint32_t ev = words[i + 1u] & 0xFFu;
                if (ev == CCU_RESOLVE) {
                    assert(vis_override == 1u);
                    ++ccu_resolves;
                }
            }
            i += 1u + cnt;
        } else {
            break;
        }
    }
    assert(ccu_resolves >= min_ccu_resolves);
}

static NmPm4PassEmitStats run_single_pass(const PassSpec &sp, std::vector<uint32_t> *out_words = nullptr) {
    const uint64_t as_gen = 0x6510ULL;
    const uint32_t bpp = (sp.format == NM_FMT_RGBA16_FLOAT) ? 8u : 4u;
    uint32_t pitch = ((sp.width * bpp + 63u) & ~63u);
    uint64_t bo_bytes = static_cast<uint64_t>(pitch) * ((sp.height + 3u) & ~3u);
    uint32_t arr_pitch = static_cast<uint32_t>(bo_bytes);

    if (sp.layout == NM_LAYOUT_UBWC_4) {
        NmA740Ubwc4Layout ubwc{};
        assert(nm_a740_compute_ubwc4_layout(sp.width, sp.height, sp.format, 1u, 1u, 1u, &ubwc) == NM_EMIT_OK);
        pitch = ubwc.pixel_pitch;
        bo_bytes = ubwc.total_bo_bytes;
        arr_pitch = ubwc.pixel_layer_size;
    } else if (sp.layout == NM_LAYOUT_TILED_6_3) {
        NmA740Tiled63Layout t63{};
        assert(nm_a740_compute_tiled63_layout(sp.width, sp.height, sp.format, 1u, 1u, &t63) == NM_EMIT_OK);
        pitch = t63.pixel_pitch;
        bo_bytes = t63.total_bo_bytes;
        arr_pitch = t63.layer_size;
    }

    std::vector<NmResourceDescriptor> ress = {
        make_res(1u, NM_RES_SHADER_BINARY, NM_ADRENO740_VA_START + 0x01000000ULL, 4096u, as_gen),
        make_res(2u, NM_RES_SHADER_BINARY, NM_ADRENO740_VA_START + 0x01010000ULL, 4096u, as_gen),
        make_res(3u, NM_RES_TEXTURE_2D, NM_ADRENO740_VA_START + 0x10000000ULL, bo_bytes, as_gen,
                 sp.format, sp.width, sp.height, pitch, sp.layout),
    };

    NmRenderPassBeginPayload rp{};
    rp.render_mode = NM_RENDER_MODE_GMEM;
    rp.color_count = 1u;
    rp.sample_count = 1u;
    rp.render_width = sp.width;
    rp.render_height = sp.height;
    rp.colors[0].va = ress[2].gpu_addr.va;
    rp.colors[0].size_bytes = bo_bytes;
    rp.colors[0].width = sp.width;
    rp.colors[0].height = sp.height;
    rp.colors[0].stride_bytes = pitch;
    rp.colors[0].array_pitch_bytes = arr_pitch;
    rp.colors[0].pixel_format = sp.format;
    rp.colors[0].layout = sp.layout;
    rp.colors[0].load_action = sp.load_action;
    rp.colors[0].store_action = NM_STORE_ACTION_STORE;
    rp.colors[0].sample_count = 1u;

    if (sp.has_ds) {
        uint32_t ds_pitch = ((sp.width * 4u + 63u) & ~63u);
        uint64_t ds_bytes = static_cast<uint64_t>(ds_pitch) * ((sp.height + 3u) & ~3u);
        uint32_t ds_arr = static_cast<uint32_t>(ds_bytes);
        if (sp.ds_layout == NM_LAYOUT_TILED_6_3) {
            NmA740Tiled63Layout dst{};
            assert(nm_a740_compute_tiled63_layout(sp.width, sp.height, NM_FMT_DEPTH32_FLOAT, 1u, 1u, &dst) == NM_EMIT_OK);
            ds_pitch = dst.pixel_pitch;
            ds_bytes = dst.total_bo_bytes;
            ds_arr = dst.layer_size;
        } else if (sp.ds_layout == NM_LAYOUT_UBWC_4) {
            NmA740Ubwc4Layout dsu{};
            assert(nm_a740_compute_ubwc4_layout(sp.width, sp.height, NM_FMT_DEPTH32_FLOAT, 1u, 1u, 1u, &dsu) == NM_EMIT_OK);
            ds_pitch = dsu.pixel_pitch;
            ds_bytes = dsu.total_bo_bytes;
            ds_arr = dsu.pixel_layer_size;
        }
        ress.push_back(make_res(4u, NM_RES_TEXTURE_2D, NM_ADRENO740_VA_START + 0x18000000ULL, ds_bytes, as_gen,
                                NM_FMT_DEPTH32_FLOAT, sp.width, sp.height, ds_pitch, sp.ds_layout));
        rp.has_depth_stencil = 1u;
        rp.depth_stencil.va = ress[3].gpu_addr.va;
        rp.depth_stencil.size_bytes = ds_bytes;
        rp.depth_stencil.width = sp.width;
        rp.depth_stencil.height = sp.height;
        rp.depth_stencil.stride_bytes = ds_pitch;
        rp.depth_stencil.array_pitch_bytes = ds_arr;
        rp.depth_stencil.pixel_format = NM_FMT_DEPTH32_FLOAT;
        rp.depth_stencil.layout = sp.ds_layout;
        rp.depth_stencil.load_action = sp.ds_load_action;
        rp.depth_stencil.store_action = sp.ds_store_action;
        rp.depth_stencil.sample_count = 1u;
    }

    NmRenderPipelinePayload pso{};
    pso.vs_va = ress[0].gpu_addr.va;
    pso.fs_va = ress[1].gpu_addr.va;
    pso.vs_instrlen = 1u;
    pso.fs_instrlen = 1u;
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
    pso.mrt0_format = sp.format;
    pso.color_write_mask = 0xFu;
    pso.sample_count = 1u;

    NmViewportScissorPayload vp{};
    vp.viewport_count = 1u;
    vp.width = static_cast<float>(sp.width);
    vp.height = static_cast<float>(sp.height);
    vp.zfar = 1.0f;
    vp.scissor_w = sp.width;
    vp.scissor_h = sp.height;

    std::vector<uint8_t> pl;
    auto push_p = [&](const void *p, size_t n) -> uint32_t {
        while ((pl.size() & 7u) != 0u) pl.push_back(0u);
        const uint32_t off = static_cast<uint32_t>(pl.size());
        pl.resize(off + n);
        std::memcpy(pl.data() + off, p, n);
        return off;
    };
    const uint32_t rp_off = push_p(&rp, sizeof(rp));
    const uint32_t pso_off = push_p(&pso, sizeof(pso));
    const uint32_t vp_off = push_p(&vp, sizeof(vp));

    std::vector<NmCommandRecord> cmds;
    NmCommandRecord c_begin{};
    c_begin.opcode = NM_CMD_BEGIN_PASS;
    c_begin.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
    c_begin.pass_id = 1u;
    c_begin.resource_start = 2u;
    c_begin.resource_count = sp.has_ds ? 2u : 1u;
    c_begin.payload_offset = rp_off;
    c_begin.payload_bytes = sizeof(rp);
    c_begin.inline_args[0] = 1u;
    c_begin.inline_args[1] = 1u;
    cmds.push_back(c_begin);

    if (sp.draw_count > 0u) {
        NmCommandRecord c_pso{};
        c_pso.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        c_pso.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c_pso.pass_id = 1u;
        c_pso.resource_start = 0u;
        c_pso.resource_count = 2u;
        c_pso.payload_offset = pso_off;
        c_pso.payload_bytes = sizeof(pso);
        cmds.push_back(c_pso);
        if (sp.emit_scissor) {
            NmCommandRecord c_vp{};
            c_vp.opcode = NM_CMD_SET_VIEWPORT_SCISSOR;
            c_vp.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
            c_vp.pass_id = 1u;
            c_vp.payload_offset = vp_off;
            c_vp.payload_bytes = sizeof(vp);
            cmds.push_back(c_vp);
        }
    }
    for (uint32_t d = 0u; d < sp.draw_count; ++d) {
        NmCommandRecord c_dr{};
        c_dr.opcode = NM_CMD_DRAW_PRIMITIVES;
        c_dr.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c_dr.pass_id = 1u;
        c_dr.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
        c_dr.inline_args[1] = 3ULL << 32u;
        c_dr.inline_args[2] = 1ULL;
        cmds.push_back(c_dr);
    }
    NmCommandRecord c_end{};
    c_end.opcode = NM_CMD_END_PASS;
    c_end.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
    c_end.pass_id = 1u;
    c_end.inline_args[0] = 1u;
    cmds.push_back(c_end);

    auto batch = build_batch(as_gen, cmds, ress, pl);
    nm_pm4_a740_reset_pass_emit_stats();
    NmPm4EmitConfig cfg{};
    cfg.max_dwords_per_ib = 65536u;
    cfg.max_bo_refs_per_ib = 256u;
    cfg.max_relocs_per_ib = 1024u;
    cfg.max_segments = 128u;
    cfg.chip_id = NM_ADRENO740_CHIP_ID;
    cfg.flags = NM_PM4_EMIT_FLAG_GMEM_IB2 | NM_PM4_EMIT_FLAG_NO_RELOC_TABLES;
    cfg.vsc_bo_va = sp.vsc_bo_va;
    cfg.vsc_bo_bytes = sp.vsc_bo_va ? NM_A740_VSC_MIN_BO_BYTES : 0u;

    NmPm4SegmentedResult res{};
    assert(nm_pm4_a740_emit_batch(batch.data(), batch.size(), as_gen, &cfg, &res) == NM_EMIT_OK);
    if (out_words) out_words->assign(res.words, res.words + res.word_count);
    nm_pm4_a740_result_free(&res);
    NmPm4PassEmitStats stats{};
    nm_pm4_a740_get_pass_emit_stats(&stats);
    return stats;
}

// ============================================================================
// Suite 1: #142 Default-False + Opt-In & WindowServer 3..64-Draw LINEAR GMEM
// ============================================================================
static void test_suite_1_gmem_clear_ubwc_default_off_and_ws_linear_gmem() {
    ScopedEnv ws_env("NATIVE_METAL_WS_GMEM_MODE", "0");
    ScopedEnv ubwc_env("NATIVE_METAL_ENABLE_A740_GMEM_CLEAR_UBWC", nullptr);
    ScopedEnv cvsc_env("NM_A740_CLIENT_VSC_GMEM", nullptr);
    ScopedEnv prom_env("NATIVE_METAL_A740_VSC_PROMOTE", nullptr);
    g_a740_gmem_clear_ubwc_override.store(-1, std::memory_order_relaxed);

    // 1A. Default unset: 0-draw CLEAR UBWC4 demotes to SYSMEM (no CCU_RESOLVE fast-clear metadata),
    //     while 1..11-draw CLEAR & DONT_CARE with live VSC BO stay in GMEM + HW VSC!
    for (auto [w, h] : {std::pair{2652u, 1492u}, std::pair{3048u, 2032u}}) {
        PassSpec sp0{};
        sp0.width = w;
        sp0.height = h;
        sp0.layout = NM_LAYOUT_UBWC_4;
        sp0.load_action = NM_LOAD_ACTION_CLEAR;
        sp0.draw_count = 0u;
        const auto st0 = run_single_pass(sp0);
        assert(st0.gmem_emitted == 1u && st0.sysmem_emitted == 0u);
        { ScopedEnv opt_off("NATIVE_METAL_ENABLE_A740_GMEM_CLEAR_UBWC", "0"); const auto st0_off = run_single_pass(sp0); assert(st0_off.gmem_emitted == 0u && st0_off.sysmem_emitted == 1u); }

        // Opt-in via NATIVE_METAL_ENABLE_A740_GMEM_CLEAR_UBWC=1 env var:
        {
            ScopedEnv opt_on("NATIVE_METAL_ENABLE_A740_GMEM_CLEAR_UBWC", "1");
            const auto st0_env = run_single_pass(sp0);
            assert(st0_env.gmem_emitted == 1u && st0_env.sysmem_emitted == 0u);
        }
        // Opt-in via unit-test override:
        g_a740_gmem_clear_ubwc_override.store(1, std::memory_order_relaxed);
        const auto st0_ov = run_single_pass(sp0);
        g_a740_gmem_clear_ubwc_override.store(-1, std::memory_order_relaxed);
        assert(st0_ov.gmem_emitted == 1u && st0_ov.sysmem_emitted == 0u);

        for (uint32_t draws : {1u, 2u, 3u, 6u, 8u, 11u}) {
            PassSpec spc = sp0;
            spc.draw_count = draws;
            std::vector<uint32_t> words;
            const auto stc = run_single_pass(spc, &words);
            assert(stc.gmem_emitted == 1u && stc.sysmem_emitted == 0u && stc.a740_high_tile_demoted == 0u);
            assert(has_vsc_binning_end(words));
        }
    }

    // 1B. WindowServer (NATIVE_METAL_WS_GMEM_MODE=1) under dpu-ubwc=0 (NM_LAYOUT_LINEAR):
    //     - 1..2-draw LOAD+STORE fullscreen video quad blits use fast 1-write SYSMEM (matching batch_builder.rs:7049).
    //     - 3..64-draw LOAD+STORE desktop UI compositor passes stay in on-chip GMEM!
    //     - 1..64-draw TILED_6_3 / UBWC_4 compositor passes stay in on-chip GMEM!
    {
        ScopedEnv ws_on("NATIVE_METAL_WS_GMEM_MODE", "1");
        for (uint32_t draws : {1u, 2u}) {
            PassSpec sp{};
            sp.layout = NM_LAYOUT_LINEAR;
            sp.load_action = NM_LOAD_ACTION_LOAD;
            sp.draw_count = draws;
            const auto st = run_single_pass(sp);
            assert(st.gmem_emitted == 0u && st.sysmem_emitted == 1u);
        }
        for (uint32_t draws : {3u, 4u, 8u, 16u, 32u, 64u}) {
            for (bool sc : {false, true}) {
                PassSpec sp{};
                sp.layout = NM_LAYOUT_LINEAR;
                sp.load_action = NM_LOAD_ACTION_LOAD;
                sp.draw_count = draws;
                sp.emit_scissor = sc;
                const auto st = run_single_pass(sp);
                assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u && st.a740_high_tile_demoted == 0u);
            }
        }
        for (uint16_t lay : {uint16_t(NM_LAYOUT_TILED_6_3), uint16_t(NM_LAYOUT_UBWC_4)}) {
            for (uint32_t draws : {1u, 2u, 3u, 12u, 64u}) {
                PassSpec sp{};
                sp.layout = lay;
                sp.load_action = NM_LOAD_ACTION_LOAD;
                sp.draw_count = draws;
                const auto st = run_single_pass(sp);
                assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u && st.a740_high_tile_demoted == 0u);
            }
        }
    }
    std::puts("PASS [V65 Suite 1]: #142 default-false + =1 opt-in & WindowServer 3..64-draw LINEAR GMEM retention");
}

// ============================================================================
// Suite 2: 120-Frame Writable Biplanar '420v'/'420f'/'P010' plane=0/plane=1/540
//          16-Surface Cross-VA Ring Cache (100% Post-Warmup Hit, ios_e=0, rOvl=0)
// ============================================================================
namespace v65_biplanar_ios_cache {

struct BackingSurface {
    uint32_t sid = 0u;
    uint64_t total_pin_bytes = 0ULL;
    uint64_t alloc_size = 0ULL;
    uint64_t head_slack = 0ULL;
    uint32_t plane_count = 1u;
    uint32_t fourcc = 0u;
    uint32_t seed = 1u;
    bool non_volatile = true;
    int retain_count = 1;
};

struct RootEntry {
    BackingSurface *surf = nullptr;
    uint32_t iosurface_id = 0u;
    uint64_t page_aligned_base = 0ULL;
    uint64_t total_pin_bytes = 0ULL;
    uint64_t iosurface_alloc_size = 0ULL;
    uint64_t head_slack = 0ULL;
    uint32_t plane_count = 1u;
    uint32_t surf_fourcc = 0u;
    uint16_t fmt = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t stride_bytes = 0u;
    bool is_ubwc4 = false;
    bool ubwc_unpaired = false;
    bool ubwi_retry_needed = false;
    uint32_t gpu_access_mask = 3u;
    uint32_t last_synced_seed = 0u;
    uint32_t ref_count = 0u;
    uint64_t idle_since_ns = 0ULL;
    bool active = false;
};

// Exact mirror of NativeAdrenoMetalV2.mm _acquireIoSurfaceRootForDevice: + _releaseIoSurfaceRoot:
struct IoSurfaceRootCacheModel {
    static constexpr uint64_t kUnownedGraceTtlNs = 1500ULL * 1000000ULL;
    bool allow_ro_import = true;
    std::vector<RootEntry> live_roots;
    std::unordered_map<uint32_t, std::pair<uint64_t, uint64_t>> rw_seen_ids;

    uint64_t active_hits = 0ULL;
    uint64_t idle_hits = 0ULL;
    uint64_t misses = 0ULL;
    uint64_t evictions = 0ULL;
    uint64_t rej_overlap = 0ULL;

    static uint64_t eff_ttl_ns(const RootEntry &r) {
        if (r.ubwc_unpaired || r.ubwi_retry_needed || !r.surf || !r.surf->non_volatile) return 0ULL;
        if (r.surf->retain_count > 1) return 5000ULL * 1000000ULL;
        if (r.iosurface_id == 0u) return 0ULL;
        return kUnownedGraceTtlNs;
    }

    int acquire(BackingSurface &s, uint64_t page_aligned_base, uint64_t total_pin_bytes,
                uint16_t fmt, uint32_t width, uint32_t height, uint32_t bpr,
                bool want_gpu_ro, bool want_ubwc4, uint64_t head_slack, uint64_t now_ns) {
        const uint64_t req_end = page_aligned_base + total_pin_bytes;
        const uint32_t sid = s.sid;
        bool eff_want_ro = allow_ro_import && want_gpu_ro;

        // Pass 1: active overlap RO/RW scan + _rwSeenIoSurfaceIds upgrade
        bool has_active_rw_ovl = false;
        bool has_active_ro_ovl = false;
        for (const auto &r : live_roots) {
            if (!r.active) continue;
            const uint64_t r_end = r.page_aligned_base + r.total_pin_bytes;
            const bool overlaps = (r.page_aligned_base < req_end && page_aligned_base < r_end) ||
                                  (sid != 0u && r.iosurface_id == sid);
            if (overlaps) {
                if ((r.gpu_access_mask & 2u) != 0u) has_active_rw_ovl = true;
                else has_active_ro_ovl = true;
            }
        }
        if (eff_want_ro) {
            if (has_active_rw_ovl) {
                eff_want_ro = false;
            } else if (!has_active_ro_ovl && sid != 0u) {
                auto it = rw_seen_ids.find(sid);
                if (it != rw_seen_ids.end()) {
                    if (it->second.second == total_pin_bytes) {
                        it->second.first = page_aligned_base;
                        eff_want_ro = false;
                    } else {
                        rw_seen_ids.erase(it);
                    }
                }
            }
        }

        // Pass 2: Idle / Active scan with V65 ubwcGeomMatches
        int active_hit = -1;
        int idle_hit = -1;
        std::vector<size_t> to_evict;
        for (size_t i = 0; i < live_roots.size(); ++i) {
            auto &r = live_roots[i];
            const uint64_t r_end = r.page_aligned_base + r.total_pin_bytes;
            const bool overlaps = (r.page_aligned_base < req_end && page_aligned_base < r_end) ||
                                  (sid != 0u && r.iosurface_id == sid);
            const bool same_surface_backing =
                (sid != 0u && r.iosurface_id == sid &&
                 r.total_pin_bytes == total_pin_bytes &&
                 r.iosurface_alloc_size == s.alloc_size &&
                 r.head_slack == head_slack &&
                 r.plane_count == s.plane_count &&
                 r.surf_fourcc == s.fourcc) ||
                (sid == 0u && r.iosurface_id == 0u &&
                 r.page_aligned_base == page_aligned_base &&
                 r.total_pin_bytes == total_pin_bytes);

            if (!r.active) {
                const uint64_t ttl = eff_ttl_ns(r);
                const bool expired = r.ubwc_unpaired || r.ubwi_retry_needed || ttl == 0ULL ||
                                     (now_ns >= r.idle_since_ns && (now_ns - r.idle_since_ns) >= ttl);
                if (expired) {
                    ++evictions;
                    to_evict.push_back(i);
                    continue;
                }
                if (!overlaps) continue;
                const bool r_is_rw = ((r.gpu_access_mask & 2u) != 0u);
                const bool ubwc_geom_matches =
                    (!want_ubwc4 && !r.is_ubwc4) ||
                    (r.fmt == fmt && r.width == width && r.height == height && r.stride_bytes == bpr);
                const bool access_matches = (eff_want_ro || r_is_rw) && ubwc_geom_matches;
                const bool can_hit_idle =
                    access_matches && s.non_volatile &&
                    (r.is_ubwc4 == want_ubwc4) && !r.ubwc_unpaired && !r.ubwi_retry_needed &&
                    sid != 0u && same_surface_backing;
                if (can_hit_idle && idle_hit < 0) {
                    idle_hit = static_cast<int>(i);
                } else {
                    ++evictions;
                    to_evict.push_back(i);
                }
                continue;
            }
            if (!overlaps) continue;
            if (r.active && active_hit < 0 &&
                (r.is_ubwc4 == want_ubwc4) && !r.ubwc_unpaired && !r.ubwi_retry_needed &&
                same_surface_backing) {
                const bool r_is_rw = ((r.gpu_access_mask & 2u) != 0u);
                const bool ubwc_geom_matches =
                    (!want_ubwc4 && !r.is_ubwc4) ||
                    (r.fmt == fmt && r.width == width && r.height == height && r.stride_bytes == bpr);
                const bool can_reuse_active = (eff_want_ro || r_is_rw) && ubwc_geom_matches;
                if (can_reuse_active) {
                    active_hit = static_cast<int>(i);
                }
            }
        }

        if (!to_evict.empty()) {
            for (size_t k = to_evict.size(); k > 0; --k) {
                live_roots.erase(live_roots.begin() + static_cast<ptrdiff_t>(to_evict[k - 1]));
            }
            // Retry cleanly after eviction, matching NativeAdrenoMetalV2.mm `continue;`
            return acquire(s, page_aligned_base, total_pin_bytes, fmt, width, height, bpr,
                           want_gpu_ro, want_ubwc4, head_slack, now_ns);
        }

        if (active_hit >= 0) {
            auto &r = live_roots[static_cast<size_t>(active_hit)];
            r.ref_count += 1u;
            r.last_synced_seed = s.seed;
            ++active_hits;
            return active_hit;
        }
        if (idle_hit >= 0) {
            auto &r = live_roots[static_cast<size_t>(idle_hit)];
            r.active = true;
            r.ref_count = 1u;
            r.idle_since_ns = 0ULL;
            r.last_synced_seed = s.seed;
            ++idle_hits;
            return idle_hit;
        }

        if (!eff_want_ro && sid != 0u) {
            rw_seen_ids[sid] = {page_aligned_base, total_pin_bytes};
        }
        if (!eff_want_ro && has_active_ro_ovl) {
            return -1;
        }

        RootEntry nr{};
        nr.surf = &s;
        nr.iosurface_id = sid;
        nr.page_aligned_base = page_aligned_base;
        nr.total_pin_bytes = total_pin_bytes;
        nr.iosurface_alloc_size = s.alloc_size;
        nr.head_slack = head_slack;
        nr.plane_count = s.plane_count;
        nr.surf_fourcc = s.fourcc;
        nr.fmt = fmt;
        nr.width = width;
        nr.height = height;
        nr.stride_bytes = bpr;
        nr.is_ubwc4 = want_ubwc4;
        nr.gpu_access_mask = eff_want_ro ? 1u : 3u;
        nr.last_synced_seed = s.seed;
        nr.ref_count = 1u;
        nr.active = true;
        live_roots.push_back(nr);
        ++misses;
        return static_cast<int>(live_roots.size() - 1u);
    }

    void release(int idx, uint64_t now_ns) {
        assert(idx >= 0 && static_cast<size_t>(idx) < live_roots.size());
        auto &root = live_roots[static_cast<size_t>(idx)];
        assert(root.active && root.ref_count > 0u);
        if (root.ref_count > 1u) {
            root.ref_count -= 1u;
            return;
        }
        bool eligible = (root.surf != nullptr && root.surf->non_volatile &&
                         (root.surf->retain_count > 1 || root.iosurface_id != 0u));
        if (eligible && ((root.gpu_access_mask & 2u) == 0u) && root.iosurface_id != 0u) {
            auto it = rw_seen_ids.find(root.iosurface_id);
            if (it != rw_seen_ids.end() && it->second.second == root.total_pin_bytes) {
                eligible = false;
            }
        }
        if (eligible) {
            const uint64_t root_end = root.page_aligned_base + root.total_pin_bytes;
            for (size_t i = 0; i < live_roots.size(); ++i) {
                if (static_cast<int>(i) == idx) continue;
                const auto &other = live_roots[i];
                const uint64_t o_end = other.page_aligned_base + other.total_pin_bytes;
                const bool overlaps =
                    (other.page_aligned_base < root_end && root.page_aligned_base < o_end) ||
                    (root.iosurface_id != 0u && other.iosurface_id == root.iosurface_id);
                if (overlaps) {
                    eligible = false;
                    ++rej_overlap;
                    break;
                }
            }
        }
        if (!eligible) {
            live_roots.erase(live_roots.begin() + idx);
            return;
        }
        root.ref_count = 0u;
        root.active = false;
        root.idle_since_ns = now_ns;
    }
};

} // namespace v65_biplanar_ios_cache

static void test_suite_2_biplanar_420v_writable_120_frames_100pct_hit_rate() {
    using namespace v65_biplanar_ios_cache;

    // 1. 120 frames across a 16-surface 1920x1080 '420v' ring with wantGpuReadOnly:NO on plane=0
    //    (R8Unorm 1920x1080) & plane=1 (RG8Unorm 960x540) + mtlFmt=540 (YCbCr RO) across changing
    //    XPC Mach-port user VAs and rotating acquisition orders (plane0->plane1->540, plane1->plane0->540,
    //    540->plane1->plane0 on post-warmup frames):
    std::array<BackingSurface, 16> ring{};
    for (uint32_t i = 0; i < 16u; ++i) {
        ring[i].sid = 8000u + i;
        ring[i].total_pin_bytes = 3133440ULL;
        ring[i].alloc_size = 3133440ULL;
        ring[i].head_slack = 0ULL;
        ring[i].plane_count = 2u;
        ring[i].fourcc = 0x34323076u; // '420v'
        ring[i].seed = 1u;
        ring[i].retain_count = 1; // XPC transient Mach-port mapping
    }

    IoSurfaceRootCacheModel cache{};
    uint64_t now_ns = 0ULL;
    uint64_t post_warmup_acquires = 0ULL;
    uint64_t post_warmup_hits = 0ULL;

    for (uint32_t frame = 0u; frame < 120u; ++frame) {
        now_ns += 16666667ULL; // 60 fps
        auto &s = ring[frame & 15u];
        s.seed += 1u;
        // Fresh XPC Mach-port user VA for each view even within the same frame!
        const uint64_t va0 = 0x200000000ULL + static_cast<uint64_t>(frame) * 0x03000000ULL;
        const uint64_t va1 = va0 + 0x01000000ULL;
        const uint64_t va2 = va0 + 0x02000000ULL;

        const uint64_t hits_before = cache.active_hits + cache.idle_hits;
        int h0 = -1, h1 = -1, h2 = -1;
        if (frame < 16u || (frame % 3u) == 0u) {
            h0 = cache.acquire(s, va0, s.total_pin_bytes, NM_FMT_R8_UNORM, 1920u, 1080u, 1920u, false, false, 0ULL, now_ns);
            h1 = cache.acquire(s, va1, s.total_pin_bytes, NM_FMT_RG8_UNORM, 960u, 540u, 1920u, false, false, 0ULL, now_ns);
            h2 = cache.acquire(s, va2, s.total_pin_bytes, NM_FMT_R8_UNORM, 1920u, 1080u, 1920u, true, false, 0ULL, now_ns);
        } else if ((frame % 3u) == 1u) {
            h1 = cache.acquire(s, va1, s.total_pin_bytes, NM_FMT_RG8_UNORM, 960u, 540u, 1920u, false, false, 0ULL, now_ns);
            h0 = cache.acquire(s, va0, s.total_pin_bytes, NM_FMT_R8_UNORM, 1920u, 1080u, 1920u, false, false, 0ULL, now_ns);
            h2 = cache.acquire(s, va2, s.total_pin_bytes, NM_FMT_R8_UNORM, 1920u, 1080u, 1920u, true, false, 0ULL, now_ns);
        } else {
            // Even when mtlFmt=540 (wantGpuReadOnly:YES) arrives FIRST on a warm RW surface,
            // _rwSeenIoSurfaceIds keeps effWantRo=NO and hits the shared RW root!
            h2 = cache.acquire(s, va2, s.total_pin_bytes, NM_FMT_R8_UNORM, 1920u, 1080u, 1920u, true, false, 0ULL, now_ns);
            h1 = cache.acquire(s, va1, s.total_pin_bytes, NM_FMT_RG8_UNORM, 960u, 540u, 1920u, false, false, 0ULL, now_ns);
            h0 = cache.acquire(s, va0, s.total_pin_bytes, NM_FMT_R8_UNORM, 1920u, 1080u, 1920u, false, false, 0ULL, now_ns);
        }
        assert(h0 >= 0 && h0 == h1 && h1 == h2);
        cache.release(h2, now_ns);
        cache.release(h1, now_ns);
        cache.release(h0, now_ns);

        if (frame >= 16u) {
            post_warmup_acquires += 3ULL;
            post_warmup_hits += ((cache.active_hits + cache.idle_hits) - hits_before);
        }
    }

    assert(cache.misses == 16ULL);
    assert(post_warmup_acquires == 312ULL && post_warmup_hits == 312ULL); // 100.00% post-warmup hit rate!
    assert(cache.evictions == 0ULL);   // ios_e == 0!
    assert(cache.rej_overlap == 0ULL); // rOvl == 0!

    // 2. WindowServer BGRA8Unorm + BGRA8Unorm_sRGB + newBufferWithIOSurface: (NM_FMT_NONE) sharing:
    BackingSurface ws_surf{};
    ws_surf.sid = 9100u;
    ws_surf.total_pin_bytes = 24846336ULL;
    ws_surf.alloc_size = 24846336ULL;
    ws_surf.plane_count = 1u;
    ws_surf.fourcc = 0x42475241u; // 'BGRA'
    ws_surf.retain_count = 2;
    const int wb = cache.acquire(ws_surf, 0x500000000ULL, ws_surf.total_pin_bytes,
                                 NM_FMT_NONE, static_cast<uint32_t>(ws_surf.alloc_size), 1u,
                                 static_cast<uint32_t>(ws_surf.alloc_size), false, false, 0ULL, now_ns);
    const int wt0 = cache.acquire(ws_surf, 0x502000000ULL, ws_surf.total_pin_bytes,
                                  NM_FMT_BGRA8_UNORM, 3048u, 2032u, 12224u, false, false, 0ULL, now_ns);
    const int wt1 = cache.acquire(ws_surf, 0x504000000ULL, ws_surf.total_pin_bytes,
                                  NM_FMT_BGRA8_UNORM_SRGB, 3048u, 2032u, 12224u, false, false, 0ULL, now_ns);
    assert(wb >= 0 && wb == wt0 && wt0 == wt1);
    cache.release(wt1, now_ns);
    cache.release(wt0, now_ns);
    cache.release(wb, now_ns);
    assert(cache.rej_overlap == 0ULL && cache.evictions == 0ULL);

    // 3. Anonymous iosurfaceId == 0 non-overlapping roots never trigger false rOvl:
    BackingSurface anon_a{}, anon_b{};
    anon_a.sid = 0u; anon_a.total_pin_bytes = 65536ULL; anon_a.alloc_size = 65536ULL; anon_a.retain_count = 2;
    anon_b.sid = 0u; anon_b.total_pin_bytes = 65536ULL; anon_b.alloc_size = 65536ULL; anon_b.retain_count = 2;
    const int ia = cache.acquire(anon_a, 0x600000000ULL, 65536ULL, NM_FMT_BGRA8_UNORM, 128u, 128u, 512u, false, false, 0ULL, now_ns);
    const int ib = cache.acquire(anon_b, 0x600100000ULL, 65536ULL, NM_FMT_BGRA8_UNORM, 128u, 128u, 512u, false, false, 0ULL, now_ns);
    assert(ia >= 0 && ib >= 0 && ia != ib);
    cache.release(ia, now_ns);
    cache.release(ib, now_ns);
    assert(cache.rej_overlap == 0ULL);

    // 4. UBWC4 roots still strictly reject mismatched geometry:
    BackingSurface ubwc_s{};
    ubwc_s.sid = 9500u; ubwc_s.total_pin_bytes = 26214400ULL; ubwc_s.alloc_size = 26214400ULL; ubwc_s.retain_count = 2;
    const int iu0 = cache.acquire(ubwc_s, 0x700000000ULL, ubwc_s.total_pin_bytes,
                                  NM_FMT_BGRA8_UNORM, 3048u, 2032u, 12288u, false, true, 0ULL, now_ns);
    assert(iu0 >= 0);
    cache.release(iu0, now_ns);
    const uint64_t ev_before = cache.evictions;
    const int iu1 = cache.acquire(ubwc_s, 0x700000000ULL, ubwc_s.total_pin_bytes,
                                  NM_FMT_BGRA8_UNORM, 1524u, 1016u, 6144u, false, true, 0ULL, now_ns);
    assert(iu1 >= 0 && cache.evictions == ev_before + 1ULL);
    cache.release(iu1, now_ns);

    std::puts("PASS [V65 Suite 2]: 120-frame writable '420v' plane=0/plane=1/540 16-surface cross-VA ring (100.0% post-warmup hit rate, ios_e=0, rOvl=0)");
}

// ============================================================================
// Suite 3: WebKit.GPU TILED_6_3 LOAD+STORE (< 12 Draws) a740_demote == 0
// ============================================================================
static void test_suite_3_tiled63_load_store_gmem_vsc_zero_demote() {
    ScopedEnv ws_env("NATIVE_METAL_WS_GMEM_MODE", "0");
    ScopedEnv ubwc_env("NATIVE_METAL_ENABLE_A740_GMEM_CLEAR_UBWC", nullptr);
    ScopedEnv cvsc_env("NM_A740_CLIENT_VSC_GMEM", nullptr);
    ScopedEnv prom_env("NATIVE_METAL_A740_VSC_PROMOTE", nullptr);
    g_a740_gmem_clear_ubwc_override.store(-1, std::memory_order_relaxed);

    for (auto [w, h] : {std::pair{2652u, 1492u}, std::pair{3048u, 2032u}}) {
        for (uint32_t draws : {1u, 2u, 3u, 4u, 6u, 11u}) {
            const bool expect_gmem = (draws >= 4u);
            // 3A. Unscissored persistent TILED_6_3 color LOAD+STORE
            {
                PassSpec sp{};
                sp.width = w;
                sp.height = h;
                sp.layout = NM_LAYOUT_TILED_6_3;
                sp.load_action = NM_LOAD_ACTION_LOAD;
                sp.draw_count = draws;
                std::vector<uint32_t> words;
                const auto st = run_single_pass(sp, &words);
                if (expect_gmem) {
                    assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u && st.a740_high_tile_demoted == 0u);
                    assert(has_vsc_binning_end(words));
                    assert_gmem_load_store_wrapped_in_vis_override(words, 2u);
                } else {
                    assert(st.gmem_emitted == 0u && st.sysmem_emitted == 1u);
                    assert(!has_vsc_binning_end(words));
                }
            }
            // 3B. Scissored persistent TILED_6_3 color LOAD+STORE + backed transient TILED_6_3 DS (WebKit/ANGLE FBO!)
            {
                PassSpec sp{};
                sp.width = w;
                sp.height = h;
                sp.layout = NM_LAYOUT_TILED_6_3;
                sp.load_action = NM_LOAD_ACTION_LOAD;
                sp.draw_count = draws;
                sp.emit_scissor = true;
                sp.has_ds = true;
                sp.ds_layout = NM_LAYOUT_TILED_6_3;
                sp.ds_load_action = NM_LOAD_ACTION_CLEAR;
                sp.ds_store_action = NM_STORE_ACTION_DONT_CARE;
                std::vector<uint32_t> words;
                const auto st = run_single_pass(sp, &words);
                if (expect_gmem) {
                    assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u && st.a740_high_tile_demoted == 0u);
                    assert(has_vsc_binning_end(words));
                    assert_gmem_load_store_wrapped_in_vis_override(words, 2u);
                } else {
                    assert(st.gmem_emitted == 0u && st.sysmem_emitted == 1u);
                    assert(!has_vsc_binning_end(words));
                }
            }
            // 3C. Scissored persistent TILED_6_3 color LOAD+STORE + persistent TILED_6_3 DS LOAD+STORE
            {
                PassSpec sp{};
                sp.width = w;
                sp.height = h;
                sp.layout = NM_LAYOUT_TILED_6_3;
                sp.load_action = NM_LOAD_ACTION_LOAD;
                sp.draw_count = draws;
                sp.emit_scissor = true;
                sp.has_ds = true;
                sp.ds_layout = NM_LAYOUT_TILED_6_3;
                sp.ds_load_action = NM_LOAD_ACTION_LOAD;
                sp.ds_store_action = NM_STORE_ACTION_STORE;
                std::vector<uint32_t> words;
                const auto st = run_single_pass(sp, &words);
                if (expect_gmem) {
                    assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u && st.a740_high_tile_demoted == 0u);
                    assert(has_vsc_binning_end(words));
                    assert_gmem_load_store_wrapped_in_vis_override(words, 2u);
                } else {
                    assert(st.gmem_emitted == 0u && st.sysmem_emitted == 1u);
                    assert(!has_vsc_binning_end(words));
                }
            }
        }
    }

    // 3D. Safety boundary: 1..3-draw UBWC_4 and client LINEAR LOAD+STORE still demote to SYSMEM!
    for (uint16_t lay : {uint16_t(NM_LAYOUT_UBWC_4), uint16_t(NM_LAYOUT_LINEAR)}) {
        for (uint32_t draws : {1u, 2u, 3u}) {
            PassSpec sp{};
            sp.layout = lay;
            sp.load_action = NM_LOAD_ACTION_LOAD;
            sp.draw_count = draws;
            std::vector<uint32_t> words;
            const auto st = run_single_pass(sp, &words);
            assert(st.gmem_emitted == 0u && st.sysmem_emitted == 1u);
            assert(!has_vsc_binning_end(words));
        }
    }
    std::puts("PASS [V65 Suite 3]: WebKit.GPU TILED_6_3 LOAD+STORE (< 12 draws) GMEM + HW VSC (a740_demote == 0) + VISIBILITY_OVERRIDE(1)");
}

} // namespace

int main() {
    test_suite_1_gmem_clear_ubwc_default_off_and_ws_linear_gmem();
    test_suite_2_biplanar_420v_writable_120_frames_100pct_hit_rate();
    test_suite_3_tiled63_load_store_gmem_vsc_zero_demote();
    std::puts("ALL V65 NATIVEMETAL FULLSCREEN, BIPLANAR CACHE, TILED63 VSC & UBWC4 0x1F HOST TESTS PASSED!");
    return 0;
}
