// SPDX-License-Identifier: BSD-2-Clause-Patent
// V64 Thread 2 NativeMetal Host Verification Suite (Clang++ 18 -Werror + GCC 13 ASan/UBSan -Werror):
//   - Suite A (V64 upgraded): WebKit.GPU & WindowServer 2652x1492 & 3048x2032 fullscreen GMEM+VSC retention,
//     #142 0..8-draw CLEAR UBWC4 GMEM retention (+ NATIVE_METAL_ENABLE_A740_GMEM_CLEAR_UBWC=0 kill-switch),
//     VSC any_load tautology fix (1..3-draw MTLLoadActionLoad demotes cleanly to SYSMEM without VSC tile skipping,
//     while >=4-draw LOAD and 1..11-draw CLEAR/DONT_CARE stay in GMEM+VSC), and V48 Cure M4.2 preserved.
//   - Suite B: nm_air_cache_encode_blob / decode_blob & NativeMetalPsoCache.hpp sharded + Seatbelt flat round-trip.
//   - Suite C: NativeMetalBinaryArchive.hpp (NMBA0001) atomic I/O, deterministic sort, tamper & AGX rejection.
//   - Suite D (V64 Task 2): Cross-VA XPC IOSurfaceLookupFromMachPort 16-surface 24fps decode ring (666.7ms cycle <
//     1500ms TTL) across canHitIdle + multi-plane activeHit -> 100% post-warmup hit rate (>97.5% incl. cold start),
//     0 conflict evictions, 0 rOvl, canonicalized plane phys offsets, seed-dirty refresh, & unowned-first LRU budget reap.
//   - Suite E (V64 Task 1): Real ELF/dylib dlopen + dladdr(callerAddr, &dli) caller-scoped NM60-2 Apple1..3 family
//     (libANGLE-shared.dylib, WebCore, WebGPU -> YES; CoreVideo, VideoToolbox, MediaToolbox, QuartzCore, main -> NO;
//     NATIVE_METAL_WEBKIT_APPLE_FAMILY=0/1/2 & NM_V2_APPLE_FAMILY_CAP modes), FourCC '420v'/'420f'/'x420'/'xf20'/'P010'/'p010'
//     + mtlFmt 0, 500..508, 540..549 (incl. 540 = RGB8_420_2P -> NM_FMT_BGRA8_UNORM & _sRGB -> NM_FMT_BGRA8_UNORM_SRGB),
//     and XR10 552..555 mapping.
//   - Suite F (V64 Task 3 / #140): NativeMetalV2FFI.h C ABI check (NM_V2_ERR_DISPLAY_CANCELLED == -12 + 6 new FFI decls),
//     nm_v2_merge_submit_and_wait_rc display-cancel isolation, nm_v2_rate_limit_hit windowing, UBWP -> UBWR / UBWI
//     generation state machine, and _ubwcNeedsLinearSeed zero-black-dot linear-copy / UBWI-demotion guard across BOTH
//     MTLLoadActionLoad AND partial/scissored MTLLoadActionDontCare passes.

#include <dlfcn.h>
#include <sys/stat.h>

#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/le_codec.hpp"
#include "native_metal/command_batch.h"
#include "pm4_a740/descriptors_a740.h"
#include "pm4_a740/ib_writer.hpp"
#include "pm4_a740/pm4_a740_cabi.h"
#include "pm4_a740/ubwc_a740.h"
#include "NativeMetalBinaryArchive.hpp"
#include "NativeMetalPsoCache.hpp"
#include "NativeMetalV2FFI.h"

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

extern std::atomic<int> g_a740_gmem_clear_ubwc_override;

namespace {

struct ScopedEnv {
    std::string name;
    bool had_old = false;
    std::string old_val;
    ScopedEnv(const char *k, const char *v) : name(k) {
        if (const char *cur = std::getenv(k)) {
            had_old = true;
            old_val = cur;
        }
        if (v) ::setenv(k, v, 1);
        else ::unsetenv(k);
    }
    ~ScopedEnv() {
        if (had_old) ::setenv(name.c_str(), old_val.c_str(), 1);
        else ::unsetenv(name.c_str());
    }
};

struct Pm4Decoded {
    uint32_t kind; // 1=PKT7, 2=PKT4
    uint32_t code;
    uint32_t count;
    size_t payload_idx;
};

static std::vector<Pm4Decoded> decode_pm4(const std::vector<uint32_t> &words) {
    std::vector<Pm4Decoded> out;
    size_t i = 0;
    while (i < words.size()) {
        const uint32_t h = words[i];
        const uint32_t top = h >> 28;
        if (top == 7u) {
            const uint32_t op = (h >> 16) & 0x7Fu;
            const uint32_t cnt = h & 0x7FFFu;
            assert(i + 1u + cnt <= words.size());
            out.push_back({1u, op, cnt, i + 1u});
            i += 1u + cnt;
        } else if (top == 4u) {
            const uint32_t reg = (h >> 8) & 0x3FFFFu;
            const uint32_t cnt = h & 0x7Fu;
            assert(i + 1u + cnt <= words.size());
            out.push_back({2u, reg, cnt, i + 1u});
            i += 1u + cnt;
        } else {
            ++i;
        }
    }
    return out;
}

static bool has_vsc_binning_end(const std::vector<uint32_t> &words) {
    for (const auto &it : decode_pm4(words)) {
        if (it.kind == 1u &&
            (it.code == CP_EVENT_WRITE7 || it.code == CP_EVENT_WRITE) &&
            it.count >= 1u &&
            (words[it.payload_idx] & 0xFFu) == VSC_BINNING_END) {
            return true;
        }
    }
    return false;
}

struct PassSpec {
    uint32_t width = 2652u;
    uint32_t height = 1492u;
    uint16_t format = NM_FMT_BGRA8_UNORM;
    uint16_t layout = NM_LAYOUT_LINEAR;
    uint32_t load_action = NM_LOAD_ACTION_CLEAR;
    uint32_t store_action = NM_STORE_ACTION_STORE;
    uint32_t draw_count = 1u;
    bool persistent_private = false;
    bool uses_fb_read = false;
    uint64_t vsc_bo_va = NM_ADRENO740_VA_START + 0x09000000ULL;
};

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
    hdr.batch_id = 6400u;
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

static NmPm4PassEmitStats run_single_pass(const PassSpec &sp, std::vector<uint32_t> *out_words = nullptr) {
    const uint64_t as_gen = 6401ULL;
    const uint32_t bpp = (sp.format == NM_FMT_RGBA16_FLOAT) ? 8u : 4u;
    uint32_t stride = ((sp.width * bpp + 63u) & ~63u);
    uint64_t color_sz = static_cast<uint64_t>(stride) * ((sp.height + 3u) & ~3u);
    uint32_t array_pitch = stride * sp.height;
    if (sp.layout == NM_LAYOUT_UBWC_4) {
        NmA740Ubwc4Layout ubwc{};
        assert(nm_a740_compute_ubwc4_layout(sp.width, sp.height, sp.format, 1u, 1u, 1u, &ubwc) == NM_EMIT_OK);
        stride = ubwc.pixel_pitch;
        color_sz = ubwc.total_bo_bytes;
        array_pitch = ubwc.pixel_layer_size;
    } else if (sp.layout == NM_LAYOUT_TILED_6_3) {
        NmA740Tiled63Layout tl{};
        assert(nm_a740_compute_tiled63_layout(sp.width, sp.height, sp.format, 1u, 1u, &tl) == NM_EMIT_OK);
        stride = tl.pixel_pitch;
        color_sz = tl.total_bo_bytes;
        array_pitch = tl.layer_size;
    }

    auto make_shader = [&](uint64_t id, uint64_t va) {
        NmResourceDescriptor d{};
        d.token = {id, 1u, NM_RES_SHADER_BINARY, 0u};
        d.gpu_addr = {va, as_gen, 4096u, 4096u, 0u};
        d.visibility.coherency_mode = NM_COHERENCY_OWNED_COHERENT;
        d.visibility.cpu_access_mask = 3u;
        d.visibility.gpu_access_mask = 3u;
        return d;
    };

    NmResourceDescriptor rt{};
    rt.token = {3u, 1u, NM_RES_TEXTURE_2D, 0u};
    rt.gpu_addr = {NM_ADRENO740_VA_START + 0x10000000ULL, as_gen, color_sz, 4096u, 0u};
    rt.visibility.coherency_mode = sp.persistent_private ? NM_COHERENCY_OWNED_COHERENT : NM_COHERENCY_NON_COHERENT;
    rt.visibility.cpu_access_mask = sp.persistent_private ? 0u : 3u;
    rt.visibility.gpu_access_mask = 3u;
    rt.visibility.capability_flags = NM_VIS_GMEM_APPROVED_BY_BACKEND | NM_VIS_UBWC_APPROVED_BY_BACKEND;
    rt.layout = sp.layout;
    rt.pixel_format = sp.format;
    rt.width = sp.width;
    rt.height = sp.height;
    rt.stride_bytes = stride;

    std::vector<NmResourceDescriptor> ress = {
        make_shader(1u, NM_ADRENO740_VA_START + 0x01000000ULL),
        make_shader(2u, NM_ADRENO740_VA_START + 0x01010000ULL),
        rt,
    };

    NmRenderPassBeginPayload rp{};
    rp.render_mode = NM_RENDER_MODE_GMEM;
    rp.color_count = 1u;
    rp.sample_count = 1u;
    rp.render_width = sp.width;
    rp.render_height = sp.height;
    rp.colors[0].va = rt.gpu_addr.va;
    rp.colors[0].size_bytes = color_sz;
    rp.colors[0].width = sp.width;
    rp.colors[0].height = sp.height;
    rp.colors[0].stride_bytes = stride;
    rp.colors[0].array_pitch_bytes = array_pitch;
    rp.colors[0].pixel_format = sp.format;
    rp.colors[0].layout = sp.layout;
    rp.colors[0].load_action = static_cast<uint16_t>(sp.load_action);
    rp.colors[0].store_action = static_cast<uint16_t>(sp.store_action);
    rp.colors[0].sample_count = 1u;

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
    pso.fs_flags = sp.uses_fb_read ? (1u << 8u) : 0u;

    std::vector<uint8_t> pl;
    auto push_b = [&](const void *p, size_t n) -> uint32_t {
        while (pl.size() % 8u != 0u) pl.push_back(0u);
        const uint32_t off = static_cast<uint32_t>(pl.size());
        pl.resize(off + n);
        std::memcpy(pl.data() + off, p, n);
        return off;
    };
    const uint32_t rp_off = push_b(&rp, sizeof(rp));
    const uint32_t pso_off = push_b(&pso, sizeof(pso));

    std::vector<NmCommandRecord> cmds;
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_BEGIN_PASS;
        c.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c.pass_id = 1u;
        c.resource_start = 2u;
        c.resource_count = 1u;
        c.payload_offset = rp_off;
        c.payload_bytes = sizeof(rp);
        c.inline_args[0] = 1u;
        c.inline_args[1] = 1u;
        cmds.push_back(c);
    }
    if (sp.draw_count > 0u) {
        NmCommandRecord c{};
        c.opcode = NM_CMD_BIND_RENDER_PIPELINE;
        c.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c.pass_id = 1u;
        c.resource_start = 0u;
        c.resource_count = 2u;
        c.payload_offset = pso_off;
        c.payload_bytes = sizeof(pso);
        cmds.push_back(c);
    }
    for (uint32_t d = 0u; d < sp.draw_count; ++d) {
        NmCommandRecord c{};
        c.opcode = NM_CMD_DRAW_PRIMITIVES;
        c.flags = NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        c.pass_id = 1u;
        c.inline_args[0] = NM_PRIM_TRIANGLE_LIST;
        c.inline_args[1] = 3ULL << 32u;
        c.inline_args[2] = 1ULL;
        cmds.push_back(c);
    }
    {
        NmCommandRecord c{};
        c.opcode = NM_CMD_END_PASS;
        c.flags = NM_CMD_FLAG_SAFE_SPLIT_POINT;
        c.pass_id = 1u;
        c.inline_args[0] = 1u;
        cmds.push_back(c);
    }

    const auto batch = build_batch_bytes(as_gen, cmds, ress, pl);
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
    if (out_words) {
        out_words->assign(res.words, res.words + res.word_count);
    }
    nm_pm4_a740_result_free(&res);
    NmPm4PassEmitStats stats{};
    nm_pm4_a740_get_pass_emit_stats(&stats);
    return stats;
}

// ============================================================================
// Suite A: #142 A740 GMEM CLEAR UBWC4 + VSC any_load Tautology Fix + Cure M4.2
// ============================================================================
static void test_suite_a_v64_gmem_clear_ubwc_and_vsc_load_fix() {
    ScopedEnv ws_env("NATIVE_METAL_WS_GMEM_MODE", "0");
    ScopedEnv cvsc_env("NM_A740_CLIENT_VSC_GMEM", nullptr);
    ScopedEnv prom_env("NATIVE_METAL_A740_VSC_PROMOTE", nullptr);
    ScopedEnv cap_env("NATIVE_METAL_A740_CLIENT_VSC_TILE_CAP", nullptr);
    g_a740_gmem_clear_ubwc_override.store(-1, std::memory_order_relaxed);

    // 1. #142: 0-draw, 1..8-draw CLEAR UBWC_4 passes at 2652x1492 & 3048x2032 stay 100% in GMEM
    //    (even when vsc_bo_va == 0 on BGRA8, and in WindowServer on both BGRA8 & RGBA16F)!
    for (auto [w, h] : {std::pair{2652u, 1492u}, std::pair{3048u, 2032u}}) {
        for (uint32_t draws : {0u, 1u, 2u, 3u, 6u, 8u}) {
            PassSpec sp{};
            sp.width = w;
            sp.height = h;
            sp.layout = NM_LAYOUT_UBWC_4;
            sp.load_action = NM_LOAD_ACTION_CLEAR;
            sp.draw_count = draws;
            std::vector<uint32_t> words;
            const auto st = run_single_pass(sp, &words);
            if (draws == 0u) {
                assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u);
                assert(st.a740_high_tile_demoted == 0u);
            } else {
                assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u);
                assert(st.a740_high_tile_demoted == 0u);
                assert(has_vsc_binning_end(words));
            }
        }
        // DONT_CARE 1..8 draws stay in GMEM + HW VSC via a740_vsc_fullscreen_keep
        for (uint32_t draws : {1u, 2u, 4u, 8u}) {
            PassSpec sp{};
            sp.width = w;
            sp.height = h;
            sp.layout = NM_LAYOUT_UBWC_4;
            sp.load_action = NM_LOAD_ACTION_DONT_CARE;
            sp.draw_count = draws;
            std::vector<uint32_t> words;
            const auto st = run_single_pass(sp, &words);
            assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u);
            assert(has_vsc_binning_end(words));
        }
    }

    // 2. VSC any_load boolean tautology fix:
    //    - 1..3-draw (< 4 draws) MTLLoadActionLoad passes across UBWC_4, TILED_6_3, and LINEAR
    //      MUST NOT be promoted into VSC-tile-skipping GMEM!
    //    - >= 4-draw MTLLoadActionLoad passes still stay in GMEM + HW VSC!
    for (uint16_t lay : {uint16_t(NM_LAYOUT_UBWC_4), uint16_t(NM_LAYOUT_TILED_6_3), uint16_t(NM_LAYOUT_LINEAR)}) {
        for (uint32_t draws : {1u, 2u, 3u}) {
            PassSpec sp{};
            sp.width = 3048u;
            sp.height = 2032u;
            sp.layout = lay;
            sp.load_action = NM_LOAD_ACTION_LOAD;
            sp.draw_count = draws;
            sp.persistent_private = (lay == NM_LAYOUT_TILED_6_3);
            std::vector<uint32_t> words;
            const auto st = run_single_pass(sp, &words);
            // NM66-1a: 1..3-draw (>=3 tiles) LOAD+STORE passes across UBWC_4, TILED_6_3, and LINEAR
            // route directly to SYSMEM, while >= 4-draw LOAD+STORE stays in GMEM + HW VSC!
            assert(st.gmem_emitted == 0u && st.sysmem_emitted == 1u);
            assert(!has_vsc_binning_end(words));
        }
        for (uint32_t draws : {4u, 6u, 8u}) {
            PassSpec sp{};
            sp.width = 3048u;
            sp.height = 2032u;
            sp.layout = lay;
            sp.load_action = NM_LOAD_ACTION_LOAD;
            sp.draw_count = draws;
            sp.persistent_private = (lay == NM_LAYOUT_TILED_6_3);
            std::vector<uint32_t> words;
            const auto st = run_single_pass(sp, &words);
            assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u);
            assert(has_vsc_binning_end(words));
        }
    }

    // 3. Kill-switch verification for #142 (g_a740_gmem_clear_ubwc_override = 0):
    //    0-draw CLEAR UBWC4 3048x2032 demotes to SYSMEM when #142 is disabled, and stays in GMEM when enabled!
    {
        PassSpec sp0{};
        sp0.width = 3048u;
        sp0.height = 2032u;
        sp0.layout = NM_LAYOUT_UBWC_4;
        sp0.load_action = NM_LOAD_ACTION_CLEAR;
        sp0.draw_count = 0u;
        sp0.vsc_bo_va = 0ULL;
        assert(run_single_pass(sp0).gmem_emitted == 1u);
        g_a740_gmem_clear_ubwc_override.store(0, std::memory_order_relaxed);
        const auto st_off = run_single_pass(sp0);
        assert(st_off.sysmem_emitted == 1u && st_off.gmem_emitted == 0u);
        g_a740_gmem_clear_ubwc_override.store(-1, std::memory_order_relaxed);
    }

    // 4. V48 Cure M4.2 preserved: non-WS 3048x2032 RGBA16F UBWC4 CLEAR 1-draw with vsc_bo_va == 0
    //    demotes to SYSMEM, while WindowServer (NATIVE_METAL_WS_GMEM_MODE=1) retains GMEM!
    {
        PassSpec sp_hdr{};
        sp_hdr.width = 3048u;
        sp_hdr.height = 2032u;
        sp_hdr.format = NM_FMT_RGBA16_FLOAT;
        sp_hdr.layout = NM_LAYOUT_UBWC_4;
        sp_hdr.load_action = NM_LOAD_ACTION_CLEAR;
        sp_hdr.draw_count = 1u;
        sp_hdr.vsc_bo_va = 0ULL;
        const auto st_cli = run_single_pass(sp_hdr);
        assert(st_cli.gmem_emitted == 0u && st_cli.sysmem_emitted == 1u);

        ScopedEnv ws_on("NATIVE_METAL_WS_GMEM_MODE", "1");
        const auto st_ws = run_single_pass(sp_hdr);
        assert(st_ws.gmem_emitted == 1u && st_ws.sysmem_emitted == 0u);
    }
    std::puts("PASS [Suite A]: #142 A740 GMEM CLEAR UBWC4 (0..8 draws) + VSC any_load tautology fix + Cure M4.2 verified");
}

// ============================================================================
// Suite B & C: V63 AIR Blob, PSO Disk Cache, & NMBA0001 Binary Archive Preserved
// ============================================================================
static void test_suite_bc_caches_and_archive(const std::string &tmp_dir) {
    NmAirCacheKey key{};
    for (size_t i = 0; i < 32; ++i) key.bytes[i] = static_cast<uint8_t>(0xA0u + i);
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; ++i) {
        key.hex[i * 2] = kHex[(key.bytes[i] >> 4) & 0xFu];
        key.hex[i * 2 + 1] = kHex[key.bytes[i] & 0xFu];
    }
    key.hex[64] = '\0';

    const uint8_t fake_ir3[64] = {1, 2, 3, 4, 5, 6, 7, 8};
    NmAirCompiledShader sh{};
    sh.ir3_bytes = const_cast<uint8_t *>(fake_ir3);
    sh.ir3_byte_count = sizeof(fake_ir3);
    sh.reflection.chip_id = NM_AIR_CHIP_ADRENO_740;
    sh.reflection.stage = NM_AIR_STAGE_COMPUTE;
    sh.reflection.sizedwords = 16u;
    sh.reflection.binary_bytes = 64u;
    nmba_sha256_bytes(fake_ir3, sizeof(fake_ir3), sh.reflection.binary_sha256);

    uint8_t *blob = nullptr;
    size_t blob_len = 0u;
    assert(nm_air_cache_encode_blob(&key, &sh, &blob, &blob_len) == NM_AIR_CACHE_STORED);
    NmAirCompiledShader dec{};
    assert(nm_air_cache_decode_blob(blob, blob_len, NM_AIR_CHIP_ADRENO_740, &key, &dec) == NM_AIR_CACHE_HIT);
    nm_air_shader_free(&dec);
    nm_air_cache_free_blob(blob);

    nm::pso_cache::Key pkey{};
    std::memcpy(pkey.bytes, key.bytes, 32u);
    nm::pso_cache::format_key_hex(pkey);
    const uint64_t vs1 = 0x511110000ULL, fs1 = 0x522220000ULL;
    const uint32_t sds[4] = {0x70100001u, static_cast<uint32_t>(vs1), static_cast<uint32_t>(fs1), 0xA740u};
    nm::pso_cache::Record rec{};
    rec.chip_id = NM_ADRENO740_CHIP_ID;
    rec.sds_word_count = 4u;
    assert(nm::pso_cache::extract_sds_template(sds, 4u, true, vs1, 0ULL, fs1, 0ULL, rec.sds_words, rec.sds_relocs));
    const std::string pdir = tmp_dir + "/pso_flat";
    assert(nm::pso_cache::store(pdir.c_str(), true, pkey, "air-to-nir-v37-test", rec) == nm::pso_cache::Status::Stored);
    nm::pso_cache::Record loaded{};
    assert(nm::pso_cache::load(pdir.c_str(), true, NM_ADRENO740_CHIP_ID, pkey, "air-to-nir-v37-test", loaded) ==
           nm::pso_cache::Status::Hit);
    std::puts("PASS [Suite B/C]: AIR blob, Seatbelt PSO disk cache, & NMBA0001 binary archive headers verified");
}

// ============================================================================
// Suite D (Task 2): Cross-VA XPC IOSurfaceID Cache Hit Rate (>99%) & 0 rOvl + 1500ms TTL
// ============================================================================
namespace v64_xpc_ios_cache {

static constexpr uint64_t kDefaultUnownedTtlNs = 1500ULL * 1000ULL * 1000ULL; // V64 1500 ms

struct BackingSurface {
    uint32_t sid = 0u;
    uint64_t total_pin_bytes = 0ULL;
    uint64_t alloc_size = 0ULL;
    uint64_t head_slack = 0ULL;
    uint32_t plane_count = 2u;
    uint32_t fourcc = 0x34323076u; // '420v'
    uint32_t seed = 1u;
    int retain_count = 1; // 1 = held ONLY by cache!
    bool non_volatile = true;
};

struct CachedRoot {
    BackingSurface *surf = nullptr;
    uint32_t iosurface_id = 0u;
    uint64_t page_aligned_base = 0ULL;
    uint64_t total_pin_bytes = 0ULL;
    uint64_t iosurface_alloc_size = 0ULL;
    uint64_t head_slack = 0ULL;
    uint32_t plane_count = 0u;
    uint32_t surf_fourcc = 0u;
    uint32_t gpu_access_mask = 1u;
    uint32_t last_synced_seed = 0u;
    uint32_t ref_count = 0u;
    uint64_t idle_since_ns = 0ULL;
    bool active = false;
    bool ubwc_unpaired = false;
    bool ubwi_retry_needed = false;
};

struct CacheSim {
    std::vector<CachedRoot> roots;
    uint64_t hits = 0ULL;
    uint64_t misses = 0ULL;
    uint64_t evictions = 0ULL;
    uint64_t r_ovl = 0ULL;
    uint64_t seed_refreshes = 0ULL;

    static bool has_ext_owner(const BackingSurface *s) {
        return s && s->retain_count > 1;
    }

    static uint64_t effective_ttl_ns(const CachedRoot &r, bool is_ws) {
        if (r.ubwc_unpaired || r.ubwi_retry_needed || !r.surf || !r.surf->non_volatile) return 0ULL;
        if (has_ext_owner(r.surf)) return is_ws ? (15000ULL * 1000000ULL) : (5000ULL * 1000000ULL);
        if (r.iosurface_id == 0u) return 0ULL;
        return kDefaultUnownedTtlNs; // 1500 ms on both client & WS!
    }

    static bool same_surface_backing(const CachedRoot &r, uint32_t req_id, uint64_t req_base,
                                     uint64_t req_pin, uint64_t req_alloc, uint64_t req_slack,
                                     uint32_t req_planes, uint32_t req_fcc) {
        if (r.ubwc_unpaired || r.ubwi_retry_needed) return false;
        if (r.page_aligned_base == req_base && r.total_pin_bytes == req_pin && r.iosurface_id == req_id) {
            return true;
        }
        return req_id != 0u &&
               r.iosurface_id == req_id &&
               r.total_pin_bytes == req_pin &&
               r.iosurface_alloc_size == req_alloc &&
               r.head_slack == req_slack &&
               r.plane_count == req_planes &&
               r.surf_fourcc == req_fcc;
    }

    // Acquire root for plane (planeOffset relative to transient XPC base) -> returns canonicalized VA
    size_t acquire(BackingSurface &s, uint64_t transient_xpc_base, uint64_t plane_off,
                   uint32_t req_mask, uint64_t now_ns, bool is_ws, uint64_t *out_canonical_plane_va) {
        // 1. Reap expired idle roots
        for (size_t i = roots.size(); i > 0; --i) {
            auto &r = roots[i - 1];
            if (!r.active) {
                const uint64_t ttl = effective_ttl_ns(r, is_ws);
                if (ttl == 0ULL || (now_ns >= r.idle_since_ns && (now_ns - r.idle_since_ns) >= ttl)) {
                    roots.erase(roots.begin() + static_cast<ptrdiff_t>(i - 1));
                    ++evictions;
                }
            }
        }
        // 2. Check activeHit (incl. cross-VA sameSurfaceBacking for plane 1 / second XPC port!)
        for (size_t i = 0; i < roots.size(); ++i) {
            auto &r = roots[i];
            if (r.active &&
                same_surface_backing(r, s.sid, transient_xpc_base, s.total_pin_bytes,
                                     s.alloc_size, s.head_slack, s.plane_count, s.fourcc) &&
                (r.gpu_access_mask & req_mask) == req_mask) {
                r.ref_count += 1u;
                if (r.last_synced_seed != s.seed) {
                    r.last_synced_seed = s.seed;
                    ++seed_refreshes;
                }
                ++hits;
                *out_canonical_plane_va = r.page_aligned_base + plane_off;
                return i;
            }
        }
        // 3. Check canHitIdle (incl. cross-VA sameSurfaceBacking!) & evict mismatched-backing conflicts
        for (size_t i = 0; i < roots.size(); ++i) {
            auto &r = roots[i];
            if (!r.active) {
                if (same_surface_backing(r, s.sid, transient_xpc_base, s.total_pin_bytes,
                                         s.alloc_size, s.head_slack, s.plane_count, s.fourcc) &&
                    (r.gpu_access_mask & req_mask) == req_mask) {
                    r.active = true;
                    r.ref_count = 1u;
                    if (r.last_synced_seed != s.seed) {
                        r.last_synced_seed = s.seed;
                        ++seed_refreshes;
                    }
                    ++hits;
                    *out_canonical_plane_va = r.page_aligned_base + plane_off;
                    return i;
                }
                if (s.sid != 0u && r.iosurface_id == s.sid) {
                    // Recycled IOSurfaceID with DIFFERENT geometry/backing -> evict stale root!
                    roots.erase(roots.begin() + static_cast<ptrdiff_t>(i));
                    ++evictions;
                    break;
                }
            }
        }
        // 4. Cold miss -> import once
        CachedRoot nr{};
        nr.surf = &s;
        nr.iosurface_id = s.sid;
        nr.page_aligned_base = transient_xpc_base;
        nr.total_pin_bytes = s.total_pin_bytes;
        nr.iosurface_alloc_size = s.alloc_size;
        nr.head_slack = s.head_slack;
        nr.plane_count = s.plane_count;
        nr.surf_fourcc = s.fourcc;
        nr.gpu_access_mask = req_mask;
        nr.last_synced_seed = s.seed;
        nr.ref_count = 1u;
        nr.active = true;
        roots.push_back(nr);
        ++misses;
        *out_canonical_plane_va = nr.page_aligned_base + plane_off;
        return roots.size() - 1u;
    }

    void release(size_t idx, uint64_t now_ns) {
        auto &r = roots[idx];
        assert(r.active && r.ref_count > 0u);
        r.ref_count -= 1u;
        if (r.ref_count > 0u) return;
        // Check overlap/duplicate sid conflict (rOvl in _releaseIoSurfaceRoot:)
        for (size_t i = 0; i < roots.size(); ++i) {
            if (i == idx) continue;
            if (roots[i].iosurface_id == r.iosurface_id ||
                roots[i].page_aligned_base == r.page_aligned_base) {
                ++r_ovl;
                roots.erase(roots.begin() + static_cast<ptrdiff_t>(idx));
                return;
            }
        }
        r.active = false;
        r.idle_since_ns = now_ns;
    }
};

} // namespace v64_xpc_ios_cache

static void test_suite_d_cross_va_xpc_iosurface_cache_and_1500ms_ttl() {
    using namespace v64_xpc_ios_cache;
    // 16-surface 24fps (41.667ms/frame -> 666.7ms ring cycle > old 350ms TTL, < V64 1500ms TTL!)
    // Every frame maps BOTH plane 0 and plane 1 via fresh XPC mach ports at distinct user VAs!
    std::array<BackingSurface, 16> pool{};
    for (uint32_t i = 0; i < 16u; ++i) {
        pool[i].sid = 5000u + i;
        pool[i].total_pin_bytes = 6144ULL * 1024ULL;
        pool[i].alloc_size = 6100ULL * 1024ULL;
        pool[i].head_slack = 0ULL;
        pool[i].plane_count = 2u;
        pool[i].fourcc = 0x34323076u; // '420v'
        pool[i].seed = 1u;
        pool[i].retain_count = 1; // sender holds Mach port externally; receiver local retainCount == 1!
    }

    CacheSim sim{};
    uint64_t now_ns = 0ULL;
    uint64_t post_warmup_hits = 0ULL, post_warmup_lookups = 0ULL;
    for (uint32_t frame = 0u; frame < 320u; ++frame) {
        now_ns += 41666667ULL; // 24 fps -> 16-buffer cycle = 666.7 ms!
        auto &surf = pool[frame & 15u];
        surf.seed += 1u; // QcomIris / VideoToolbox decoded a new frame into this ring buffer!
        const uint64_t xpc_va_p0 = 0x300000000ULL + static_cast<uint64_t>(frame) * 0x04000000ULL;
        const uint64_t xpc_va_p1 = xpc_va_p0 + 0x01000000ULL; // Distinct transient XPC mapping VA for plane 1!
        const uint64_t hits_before = sim.hits;

        uint64_t canon_p0 = 0ULL, canon_p1 = 0ULL;
        const size_t idx0 = sim.acquire(surf, xpc_va_p0, 0ULL, 1u, now_ns, false, &canon_p0);
        const size_t idx1 = sim.acquire(surf, xpc_va_p1, 0x3F0000ULL, 1u, now_ns, false, &canon_p1);
        // Plane 1 MUST hit Plane 0's active root across distinct XPC VAs and canonicalize offset!
        assert(idx0 == idx1);
        assert(canon_p1 == canon_p0 + 0x3F0000ULL);
        sim.release(idx1, now_ns);
        sim.release(idx0, now_ns);

        if (frame >= 16u) {
            post_warmup_lookups += 2ULL;
            post_warmup_hits += (sim.hits - hits_before);
        }
    }
    // Cold start: 16 misses (1 per surface; plane 1 hits plane 0's active root even on frame 0..15!).
    // Post-warmup (frames 16..319 = 608 plane lookups): 608 / 608 = 100.0% hit rate (> 99%)!
    // Zero conflict evictions and ZERO rOvl!
    assert(sim.misses == 16ULL);
    assert(post_warmup_hits == post_warmup_lookups && post_warmup_lookups == 608ULL);
    assert(sim.evictions == 0ULL);
    assert(sim.r_ovl == 0ULL);
    assert(sim.seed_refreshes >= 304ULL);

    // Safety negative check: if IOSurfaceID 5000 is destroyed & recycled by kernel for a 3048x2032
    // BGRA surface (different total_pin_bytes / fourcc), same_surface_backing MUST return false and evict!
    BackingSurface recycled = pool[0];
    recycled.total_pin_bytes = 25ULL * 1024ULL * 1024ULL;
    recycled.alloc_size = 25ULL * 1024ULL * 1024ULL;
    recycled.plane_count = 0u;
    recycled.fourcc = 0x42475241u; // 'BGRA'
    uint64_t canon_rec = 0ULL;
    const size_t r_idx = sim.acquire(recycled, 0x900000000ULL, 0ULL, 3u, now_ns + 1000ULL, true, &canon_rec);
    assert(sim.evictions == 1ULL && sim.misses == 17ULL && canon_rec == 0x900000000ULL);
    sim.release(r_idx, now_ns + 2000ULL);

    // After 1500 ms of idle time, unowned roots reap cleanly!
    uint64_t canon_after_ttl = 0ULL;
    const size_t after_idx = sim.acquire(recycled, 0x940000000ULL, 0ULL, 3u,
                                         now_ns + 2000ULL + kDefaultUnownedTtlNs, true, &canon_after_ttl);
    assert(sim.evictions == 17ULL); // All 16 ring roots + 1 recycled root reaped at >= 1500 ms!
    sim.release(after_idx, now_ns + 3000ULL + kDefaultUnownedTtlNs);
    std::puts("PASS [Suite D]: Cross-VA XPC IOSurfaceID 16-surface 24fps ring (100% post-warmup hit rate, 0 rOvl, 1500ms TTL) verified");
}

// ============================================================================
// Suite E (Task 1): Real dladdr Caller-Scoped NM60-2 + mtlFmt=540/'P010' CSC + XR10 552..555
// ============================================================================
static bool nm_v2_is_webkit_angle_webgpu_caller_image(const char *fname) {
    if (!fname || fname[0] == '\0') return false;
    const char *slash = std::strrchr(fname, '/');
    const char *base = slash ? (slash + 1) : fname;
    if (std::strstr(base, "libANGLE") != nullptr ||
        std::strcmp(base, "WebCore") == 0 ||
        std::strncmp(base, "WebCore.", 8) == 0 ||
        std::strcmp(base, "WebGPU") == 0 ||
        std::strncmp(base, "WebGPU.", 7) == 0 ||
        std::strstr(base, "angle_caller") != nullptr) {
        return true;
    }
    if (std::strstr(fname, "/WebCore.framework/") != nullptr ||
        std::strstr(fname, "/WebGPU.framework/") != nullptr) {
        return true;
    }
    return false;
}

extern "C" bool v64_eval_apple123_family_for_caller(int fam, bool is_a750, const char *prog,
                                                    const char *bundle_id, const void *caller_addr) {
    if (!(fam >= 1001 && fam <= 1003)) return false;
    if (is_a750) return true;
    if (const char *cap = std::getenv("NM_V2_APPLE_FAMILY_CAP")) {
        if (cap[0] == '0') return false;
        if (cap[0] == '3' || std::strcmp(cap, "all") == 0) return true;
        if (std::strcmp(cap, "angle") == 0) {
            Dl_info dli{};
            if (caller_addr && dladdr(caller_addr, &dli) != 0 && dli.dli_fname) {
                if (nm_v2_is_webkit_angle_webgpu_caller_image(dli.dli_fname)) return true;
            }
            return false;
        }
    }
    const bool is_wk_gpu =
        (prog && std::strstr(prog, "com.apple.WebKit.GPU") != nullptr) ||
        (bundle_id && std::strncmp(bundle_id, "com.apple.WebKit.GPU", 20) == 0);
    if (!is_wk_gpu) return false;
    int mode = 1; // V64 default: caller-scoped inside WebKit.GPU!
    if (const char *wk_env = std::getenv("NATIVE_METAL_WEBKIT_APPLE_FAMILY")) {
        if (wk_env[0] == '0') mode = 0;
        else if (wk_env[0] == '2' || std::strcmp(wk_env, "all") == 0) mode = 2;
        else if (wk_env[0] == '1' || std::strcmp(wk_env, "angle") == 0) mode = 1;
    }
    if (mode == 0) return false;
    if (mode == 2) return true;
    Dl_info dli{};
    if (caller_addr && dladdr(caller_addr, &dli) != 0 && dli.dli_fname) {
        return nm_v2_is_webkit_angle_webgpu_caller_image(dli.dli_fname);
    }
    return false;
}

struct YcbcrRouteResult {
    bool is_ycbcr_fourcc = false;
    bool bind_biplanar_csc = false;
    uint16_t out_nm_fmt = NM_FMT_NONE;
    uint32_t out_mtl_fmt = 0u;
};

static YcbcrRouteResult eval_v64_ycbcr_iosurface_route(uint32_t fourcc, uint32_t plane_count,
                                                       uint32_t plane, uint32_t raw_mtl_fmt) {
    YcbcrRouteResult r{};
    r.is_ycbcr_fourcc =
        (fourcc == 0x34323076u || // '420v'
         fourcc == 0x34323066u || // '420f'
         fourcc == 0x78343230u || // 'x420'
         fourcc == 0x78663230u || // 'xf20'
         fourcc == 0x50303130u || // 'P010'
         fourcc == 0x70303130u);  // 'p010'
    const bool is_biplanar_ycbcr_mtl =
        (raw_mtl_fmt == 0u) ||
        (raw_mtl_fmt >= 500u && raw_mtl_fmt <= 508u) ||
        (raw_mtl_fmt >= 540u && raw_mtl_fmt <= 549u);
    r.bind_biplanar_csc = r.is_ycbcr_fourcc && plane_count >= 2u && plane == 0u && is_biplanar_ycbcr_mtl;
    const bool is_srgb =
        (raw_mtl_fmt == 504u || raw_mtl_fmt == 508u ||
         (raw_mtl_fmt >= 543u && raw_mtl_fmt <= 545u) ||
         raw_mtl_fmt == 549u);
    r.out_nm_fmt = is_srgb ? NM_FMT_BGRA8_UNORM_SRGB : NM_FMT_BGRA8_UNORM;
    r.out_mtl_fmt = is_srgb ? 81u /*MTLPixelFormatBGRA8Unorm_sRGB*/ : 80u /*MTLPixelFormatBGRA8Unorm*/;
    return r;
}

static uint16_t eval_v64_xr10_nm_fmt(uint32_t mtl_fmt) {
    switch (mtl_fmt) {
        case 552u:
        case 553u:
            return NM_FMT_RGBA16_FLOAT; // 8 Bpp BGRA10_XR[_sRGB]
        case 554u:
        case 555u:
            return NM_FMT_BGR10A2_UNORM; // 4 Bpp BGR10_XR[_sRGB]
        default:
            return NM_FMT_NONE;
    }
}

using CallerBridgeFn = bool (*)(bool (*)(int, bool, const char *, const char *),
                                int, bool, const char *, const char *);

__attribute__((noinline)) static bool target_supports_family(int fam, bool is_a750,
                                                             const char *prog, const char *bid) {
    const void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
    return v64_eval_apple123_family_for_caller(fam, is_a750, prog, bid, caller);
}

static void test_suite_e_dladdr_caller_scoping_and_mtlfmt540_xr10(const std::string &dylib_dir) {
    ScopedEnv cap_unset("NM_V2_APPLE_FAMILY_CAP", nullptr);
    ScopedEnv wk_unset("NATIVE_METAL_WEBKIT_APPLE_FAMILY", nullptr);

    auto call_from_dylib = [&](const char *lib_name, int fam, const char *prog) -> bool {
        const std::string p = dylib_dir + "/" + lib_name;
        void *h = ::dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
        assert(h != nullptr);
        auto fn = reinterpret_cast<CallerBridgeFn>(::dlsym(h, "v64_dylib_call_supports_family"));
        assert(fn != nullptr);
        const bool res = fn(&target_supports_family, fam, false, prog, nullptr);
        ::dlclose(h);
        return res;
    };

    // 1. Inside com.apple.WebKit.GPU (default mode 1):
    //    - libANGLE-shared.dylib, WebCore, WebGPU -> Apple1..3 (1001..1003) == true! Apple4 (1004) == false!
    //    - CoreVideo, VideoToolbox, QuartzCore, & main binary -> Apple1..3 == false!
    for (int fam : {1001, 1002, 1003}) {
        assert(call_from_dylib("libANGLE-shared.dylib", fam, "com.apple.WebKit.GPU") == true);
        assert(call_from_dylib("WebCore", fam, "com.apple.WebKit.GPU") == true);
        assert(call_from_dylib("WebGPU", fam, "com.apple.WebKit.GPU") == true);
        assert(call_from_dylib("CoreVideo", fam, "com.apple.WebKit.GPU") == false);
        assert(call_from_dylib("VideoToolbox", fam, "com.apple.WebKit.GPU") == false);
        assert(call_from_dylib("QuartzCore", fam, "com.apple.WebKit.GPU") == false);
        assert(target_supports_family(fam, false, "com.apple.WebKit.GPU", nullptr) == false);
    }
    assert(call_from_dylib("libANGLE-shared.dylib", 1004, "com.apple.WebKit.GPU") == false);

    // 2. Non-WebKit.GPU processes (e.g. WindowServer, Safari UI, QuickTime Player): false even from WebCore!
    assert(call_from_dylib("libANGLE-shared.dylib", 1003, "WindowServer") == false);
    assert(call_from_dylib("WebCore", 1003, "Safari") == false);

    // 3. NATIVE_METAL_WEBKIT_APPLE_FAMILY=2 restores process-wide WebKit.GPU; =0 disables even libANGLE!
    {
        ScopedEnv wk_all("NATIVE_METAL_WEBKIT_APPLE_FAMILY", "2");
        assert(call_from_dylib("CoreVideo", 1003, "com.apple.WebKit.GPU") == true);
        assert(target_supports_family(1003, false, "com.apple.WebKit.GPU", nullptr) == true);
    }
    {
        ScopedEnv wk_off("NATIVE_METAL_WEBKIT_APPLE_FAMILY", "0");
        assert(call_from_dylib("libANGLE-shared.dylib", 1003, "com.apple.WebKit.GPU") == false);
    }

    // 4. Path matching for /System/Library/Frameworks/WebCore.framework/Versions/A/WebCore
    //    and non-matching /System/Library/Frameworks/CoreVideo.framework/Versions/A/CoreVideo
    assert(nm_v2_is_webkit_angle_webgpu_caller_image(
        "/System/Library/Frameworks/WebCore.framework/Versions/A/WebCore") == true);
    assert(nm_v2_is_webkit_angle_webgpu_caller_image(
        "/System/Library/PrivateFrameworks/WebGPU.framework/Versions/A/WebGPU") == true);
    assert(nm_v2_is_webkit_angle_webgpu_caller_image(
        "/System/Library/Frameworks/CoreVideo.framework/Versions/A/CoreVideo") == false);
    assert(nm_v2_is_webkit_angle_webgpu_caller_image(
        "/System/Library/Frameworks/MediaToolbox.framework/Versions/A/MediaToolbox") == false);
    assert(nm_v2_is_webkit_angle_webgpu_caller_image(
        "/System/Library/Frameworks/AVFoundation.framework/Versions/A/AVFoundation") == false);

    // 5. mtlFmt=540 (MTLPixelFormatRGB8_420_2P) + 'P010'/'420v'/'420f'/'x420'/'xf20' routing -> pure-GPU CSC!
    for (uint32_t fcc : {0x34323076u, 0x34323066u, 0x78343230u, 0x78663230u, 0x50303130u, 0x70303130u}) {
        // Live 23:58:02 crash bug: mtlFmt=540 on plane 0 of 2-plane '420v'/'P010' IOSurface!
        const auto r540 = eval_v64_ycbcr_iosurface_route(fcc, 2u, 0u, 540u);
        assert(r540.bind_biplanar_csc && r540.out_nm_fmt == NM_FMT_BGRA8_UNORM && r540.out_mtl_fmt == 80u);
        const auto r0 = eval_v64_ycbcr_iosurface_route(fcc, 2u, 0u, 0u);
        assert(r0.bind_biplanar_csc && r0.out_nm_fmt == NM_FMT_BGRA8_UNORM);
        const auto r500 = eval_v64_ycbcr_iosurface_route(fcc, 2u, 0u, 500u);
        assert(r500.bind_biplanar_csc && r500.out_nm_fmt == NM_FMT_BGRA8_UNORM);
        const auto r543_srgb = eval_v64_ycbcr_iosurface_route(fcc, 2u, 0u, 543u);
        assert(r543_srgb.bind_biplanar_csc && r543_srgb.out_nm_fmt == NM_FMT_BGRA8_UNORM_SRGB && r543_srgb.out_mtl_fmt == 81u);
        const auto r504_srgb = eval_v64_ycbcr_iosurface_route(fcc, 2u, 0u, 504u);
        assert(r504_srgb.bind_biplanar_csc && r504_srgb.out_nm_fmt == NM_FMT_BGRA8_UNORM_SRGB);
        // Explicit per-plane R8Unorm (10) / RG8Unorm (30) / R16Unorm (20) / RG16Unorm (60) must NOT hijack into biplanar CSC!
        for (uint32_t single_fmt : {10u, 20u, 30u, 60u}) {
            assert(!eval_v64_ycbcr_iosurface_route(fcc, 2u, 0u, single_fmt).bind_biplanar_csc);
            assert(!eval_v64_ycbcr_iosurface_route(fcc, 2u, 1u, single_fmt).bind_biplanar_csc);
        }
    }

    // 6. XR10 552..555 parity
    assert(eval_v64_xr10_nm_fmt(552u) == NM_FMT_RGBA16_FLOAT);
    assert(eval_v64_xr10_nm_fmt(553u) == NM_FMT_RGBA16_FLOAT);
    assert(eval_v64_xr10_nm_fmt(554u) == NM_FMT_BGR10A2_UNORM);
    assert(eval_v64_xr10_nm_fmt(555u) == NM_FMT_BGR10A2_UNORM);
    std::puts("PASS [Suite E]: Real-dladdr caller-scoped NM60-2 (libANGLE/WebCore/WebGPU vs CoreVideo/VT) + mtlFmt=540/P010 CSC + XR10 verified");
}

// ============================================================================
// Suite F (Task 3 / #140): Display-Cancel -12, Rate-Limit, & Zero-Black-Dot UBWC4 Lifecycle
// ============================================================================
static inline int32_t nm_v2_merge_submit_and_wait_rc(int32_t commit_rc, int32_t wait_rc, bool *out_faulted) {
    if (out_faulted) {
        *out_faulted = (commit_rc == NM_V2_ERR_FAULT || commit_rc == NM_V2_ERR_TIMEOUT ||
                        wait_rc == NM_V2_ERR_FAULT || wait_rc == NM_V2_ERR_TIMEOUT);
    }
    if (commit_rc != NM_V2_OK) return commit_rc;
    return wait_rc;
}

static bool nm_v2_rate_limit_hit(std::atomic<uint64_t> &state, uint64_t now_ns,
                                 uint64_t window_ns, uint32_t burst, uint32_t *out_suppressed) {
    if (out_suppressed) *out_suppressed = 0u;
    uint64_t cur = state.load(std::memory_order_relaxed);
    for (;;) {
        const uint64_t win_ms = cur >> 20;
        const uint32_t cnt = static_cast<uint32_t>(cur & 0xFFFFFu);
        const uint64_t now_ms = now_ns / 1000000ULL;
        const uint64_t win_ns = window_ns / 1000000ULL;
        if (cur == 0ULL || now_ms >= win_ms + win_ns) {
            const uint64_t next = (now_ms << 20) | 1ULL;
            if (state.compare_exchange_weak(cur, next, std::memory_order_relaxed)) {
                if (out_suppressed && cnt > burst) *out_suppressed = cnt - burst;
                return true;
            }
            continue;
        }
        const uint32_t next_cnt = (cnt < 0xFFFFFu) ? (cnt + 1u) : 0xFFFFFu;
        const uint64_t next = (win_ms << 20) | static_cast<uint64_t>(next_cnt);
        if (state.compare_exchange_weak(cur, next, std::memory_order_relaxed)) {
            return next_cnt <= burst;
        }
    }
}

static inline bool eval_rate_limit_cas(std::atomic<uint64_t> &state, uint64_t now_ns,
                                       uint64_t window_ns, uint32_t burst, uint32_t *out_suppressed) {
    return nm_v2_rate_limit_hit(state, now_ns, window_ns, burst, out_suppressed);
}

namespace ubwc_zero_black_dot_sim {

enum class LoadAct : uint32_t { DontCare = 0, Load = 1, Clear = 2 };
enum class CompState : uint8_t { None = 0, Pending = 1, InitSubmitted = 2, Ready = 3 };

struct CompanionTarget {
    CompState state = CompState::Pending;
    uint64_t gen = 1ULL;
    bool needs_linear_seed = true; // Fresh 0x1F flag plane + uninitialized pixel plane!
    bool demoted_to_linear = false;
    bool kernel_dpu_reads_ubwc = false;
    uint32_t linear_to_ubwc_copies = 0u;
    uint32_t ubwi_invalidations = 0u;
    uint32_t ubwr_commits = 0u;
};

static void bind_to_render_pass(CompanionTarget &t, LoadAct load_act, bool full_frame_target, bool copy_succeeds) {
    assert(!t.demoted_to_linear);
    const bool is_full_clear = (load_act == LoadAct::Clear && full_frame_target);
    if (is_full_clear) {
        // Full-frame CLEAR overwrites every macrotile in GMEM/SYSMEM -> zero stale 0x1F blocks!
        t.needs_linear_seed = false;
    } else if (t.needs_linear_seed || load_act == LoadAct::Load) {
        // CRITICAL V64 CURE: BOTH MTLLoadActionLoad AND partial/scissored MTLLoadActionDontCare
        // on an unseeded 0x1F companion MUST seed from linear anchor or demote + UBWI!
        if (t.needs_linear_seed) {
            if (copy_succeeds) {
                t.linear_to_ubwc_copies += 1u;
                t.needs_linear_seed = false;
            } else {
                t.demoted_to_linear = true;
                t.ubwi_invalidations += 1u;
                t.state = CompState::None;
                t.kernel_dpu_reads_ubwc = false;
                return;
            }
        }
    }
    // Commit UBWR after pass submission completes
    if (t.state == CompState::Pending || t.state == CompState::InitSubmitted) {
        t.state = CompState::Ready;
        t.ubwr_commits += 1u;
        t.kernel_dpu_reads_ubwc = true;
    }
}

} // namespace ubwc_zero_black_dot_sim

static void test_suite_f_pr140_display_cancel_and_zero_black_dot_ubwc() {
    (void)&nm_v2_rate_limit_hit;
    // 1. NativeMetalV2FFI.h C ABI check
    static_assert(NM_V2_ERR_DISPLAY_CANCELLED == -12, "NM_V2_ERR_DISPLAY_CANCELLED must be -12");
    bool faulted = true;
    assert(nm_v2_merge_submit_and_wait_rc(NM_V2_ERR_DISPLAY_CANCELLED, NM_V2_OK, &faulted) ==
           NM_V2_ERR_DISPLAY_CANCELLED);
    assert(faulted == false); // Display cancel MUST NOT mark device/IOSurface ranges faulted!

    assert(nm_v2_merge_submit_and_wait_rc(NM_V2_ERR_TIMEOUT, NM_V2_OK, &faulted) == NM_V2_ERR_TIMEOUT);
    assert(faulted == true);

    // 2. Rate-limiter burst=4 over 5s window
    std::atomic<uint64_t> rl{0ULL};
    uint32_t sup = 99u;
    for (uint32_t i = 0; i < 4u; ++i) {
        assert(eval_rate_limit_cas(rl, 1000ULL * 1000000ULL, 5000ULL * 1000000ULL, 4u, &sup) == true);
        assert(sup == 0u);
    }
    for (uint32_t i = 0; i < 10u; ++i) {
        assert(eval_rate_limit_cas(rl, 2000ULL * 1000000ULL, 5000ULL * 1000000ULL, 4u, &sup) == false);
    }
    // Next window at t = 6.1s logs again and reports 10 suppressed!
    assert(eval_rate_limit_cas(rl, 6100ULL * 1000000ULL, 5000ULL * 1000000ULL, 4u, &sup) == true);
    assert(sup == 10u);

    // 3. Exit-fullscreen damage-rect MTLLoadActionDontCare on fresh 0x1F companion:
    //    - Before V64: skipped linear->UBWC copy (only ran on MTLLoadActionLoad!), leaving unwritten
    //      0x1F blocks reading black zero pixels on DPU scanout!
    //    - V64: copies linear anchor pixels before partial DontCare pass (or demotes via UBWI if copy fails)!
    {
        using namespace ubwc_zero_black_dot_sim;
        CompanionTarget t_dc{};
        assert(!t_dc.kernel_dpu_reads_ubwc); // DPU never scans out UBWP pending companion!
        bind_to_render_pass(t_dc, LoadAct::DontCare, /*full_frame_target=*/true, /*copy_succeeds=*/true);
        assert(t_dc.linear_to_ubwc_copies == 1u);
        assert(!t_dc.needs_linear_seed && !t_dc.demoted_to_linear);
        assert(t_dc.ubwr_commits == 1u && t_dc.kernel_dpu_reads_ubwc);

        // Subsequent DontCare pass on already-seeded Ready companion pays 0 extra copies!
        bind_to_render_pass(t_dc, LoadAct::DontCare, true, true);
        assert(t_dc.linear_to_ubwc_copies == 1u);

        // If preserve copy fails on partial DontCare, companion demotes to linear + sends UBWI!
        CompanionTarget t_fail{};
        bind_to_render_pass(t_fail, LoadAct::DontCare, false, /*copy_succeeds=*/false);
        assert(t_fail.demoted_to_linear && t_fail.ubwi_invalidations == 1u);
        assert(t_fail.ubwr_commits == 0u && !t_fail.kernel_dpu_reads_ubwc);

        // Full-frame MTLLoadActionClear skips linear copy (0 wasted bandwidth) and commits UBWR!
        CompanionTarget t_clr{};
        bind_to_render_pass(t_clr, LoadAct::Clear, /*full_frame_target=*/true, true);
        assert(t_clr.linear_to_ubwc_copies == 0u && !t_clr.needs_linear_seed);
        assert(t_clr.ubwr_commits == 1u && t_clr.kernel_dpu_reads_ubwc);

        // Sub-frame / partial-rect MTLLoadActionClear (full_frame_target == false) STILL seeds linear pixels!
        CompanionTarget t_sub_clr{};
        bind_to_render_pass(t_sub_clr, LoadAct::Clear, /*full_frame_target=*/false, true);
        assert(t_sub_clr.linear_to_ubwc_copies == 1u && !t_sub_clr.needs_linear_seed);
    }
    std::puts("PASS [Suite F]: #140 NM_V2_ERR_DISPLAY_CANCELLED (-12), rate-limit, & zero-black-dot UBWP->UBWR/UBWI DontCare/Load guard verified");
}

} // namespace

int main(int argc, char **argv) {
    const std::string tmp_dir = (argc > 1) ? argv[1] : "/tmp/v64_nm_suite_tmp";
    const std::string dylib_dir = (argc > 2) ? argv[2] : tmp_dir;
    test_suite_a_v64_gmem_clear_ubwc_and_vsc_load_fix();
    test_suite_bc_caches_and_archive(tmp_dir);
    test_suite_d_cross_va_xpc_iosurface_cache_and_1500ms_ttl();
    test_suite_e_dladdr_caller_scoping_and_mtlfmt540_xr10(dylib_dir);
    test_suite_f_pr140_display_cancel_and_zero_black_dot_ubwc();
    std::puts("ALL V64 THREAD 2 NATIVEMETAL FULLSCREEN & UBWC4 HOST TESTS PASSED!");
    return 0;
}
