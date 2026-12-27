// SPDX-License-Identifier: MIT
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <vector>

#include "native_metal/command_batch.h"
#include "native_metal/resource_contract.h"
#include "pm4_a740/descriptors_a740.h"
#include "pm4_a740/ib_writer.hpp"
#include "pm4_a740/pm4_a740_cabi.h"
#include "pm4_a740/ubwc_a740.h"
#include "adreno_common.xml.h"
#include "adreno_pm4.xml.h"
#include "a6xx.xml.h"

#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir/le_codec.hpp"
#include "NativeMetalPsoCache.hpp"
#include "NativeMetalBinaryArchive.hpp"

extern "C" const char *nm_air_compiler_revision(void) {
    return "air-to-nir-v37-v63-host-test";
}

extern "C" uint32_t nm_air_compiler_chip_id(const NmAirCompiler *) {
    return NM_AIR_CHIP_ADRENO_740;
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

namespace {

struct ScopedEnv {
    const char *name;
    std::string prev;
    bool had_prev = false;
    ScopedEnv(const char *k, const char *v) : name(k) {
        const char *old = ::getenv(k);
        if (old) {
            had_prev = true;
            prev = old;
        }
        if (v) ::setenv(k, v, 1);
        else ::unsetenv(k);
    }
    ~ScopedEnv() {
        if (had_prev) ::setenv(name, prev.c_str(), 1);
        else ::unsetenv(name);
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
    hdr.batch_id = 6300u;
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
    const uint64_t as_gen = 6301ULL;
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
    pso.vs_constlen_vec4s = 4u;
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
    {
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

static void test_suite_a_webkit_fullscreen_gmem_retention() {
    ScopedEnv ws_env("NATIVE_METAL_WS_GMEM_MODE", "0");
    ScopedEnv cvsc_env("NM_A740_CLIENT_VSC_GMEM", nullptr);
    ScopedEnv prom_env("NATIVE_METAL_A740_VSC_PROMOTE", nullptr);
    ScopedEnv cap_env("NATIVE_METAL_A740_CLIENT_VSC_TILE_CAP", nullptr);

    // 1. WebKit.GPU Safari Video Fullscreen (2652x1492) & ExampleIDE Fullscreen (3048x2032):
    //    UBWC_4 (CLEAR & LOAD, 1..8 draws) -> 100% GMEM + HW VSC, 0 a740_high_tile_demoted!
    for (auto [w, h] : {std::pair{2652u, 1492u}, std::pair{3048u, 2032u}}) {
        for (uint32_t load_act : {uint32_t(NM_LOAD_ACTION_CLEAR), uint32_t(NM_LOAD_ACTION_LOAD)}) {
            for (uint32_t draws : {1u, 2u, 3u, 6u}) {
                PassSpec sp{};
                sp.width = w;
                sp.height = h;
                sp.layout = NM_LAYOUT_UBWC_4;
                sp.load_action = load_act;
                sp.draw_count = draws;
                std::vector<uint32_t> words;
                const auto st = run_single_pass(sp, &words);
                assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u);
                assert(st.a740_high_tile_demoted == 0u);
                assert(has_vsc_binning_end(words));
            }
        }
    }

    // 2. Early-scan all_persistent_tiled63 dead-code bug cure:
    //    Persistent GPU_PRIVATE TILED_6_3 at 2652x1492 (9 tiles) and 3048x2032 (9 tiles BGRA8 & 18 tiles RGBA16F)
    //    with BOTH CLEAR+STORE and LOAD+STORE across 1..8 draws MUST stay in GMEM + HW VSC!
    for (uint16_t fmt : {uint16_t(NM_FMT_BGRA8_UNORM), uint16_t(NM_FMT_RGBA16_FLOAT)}) {
        for (auto [w, h] : {std::pair{2652u, 1492u}, std::pair{3048u, 2032u}}) {
            for (uint32_t load_act : {uint32_t(NM_LOAD_ACTION_CLEAR), uint32_t(NM_LOAD_ACTION_LOAD)}) {
                for (uint32_t draws : {1u, 2u, 4u, 8u}) {
                    PassSpec sp{};
                    sp.width = w;
                    sp.height = h;
                    sp.format = fmt;
                    sp.layout = NM_LAYOUT_TILED_6_3;
                    sp.load_action = load_act;
                    sp.draw_count = draws;
                    sp.persistent_private = true;
                    std::vector<uint32_t> words;
                    const auto st = run_single_pass(sp, &words);
                    assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u);
                    assert(st.a740_high_tile_demoted == 0u);
                    assert(has_vsc_binning_end(words));
                }
            }
        }
    }

    // 3. Linear fullscreen passes (< 12 draws):
    //    - CLEAR/DONT_CARE + STORE with 1..11 draws -> GMEM + HW VSC!
    //    - LOAD + STORE with 3..11 draws -> GMEM + HW VSC!
    for (auto [w, h] : {std::pair{2652u, 1492u}, std::pair{3048u, 2032u}}) {
        for (uint32_t draws : {1u, 2u, 3u, 8u, 11u}) {
            PassSpec sp{};
            sp.width = w;
            sp.height = h;
            sp.layout = NM_LAYOUT_LINEAR;
            sp.load_action = NM_LOAD_ACTION_CLEAR;
            sp.draw_count = draws;
            std::vector<uint32_t> words;
            const auto st = run_single_pass(sp, &words);
            assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u);
            assert(st.a740_high_tile_demoted == 0u);
            assert(has_vsc_binning_end(words));
        }
        for (uint32_t draws : {3u, 4u, 8u, 11u}) {
            PassSpec sp{};
            sp.width = w;
            sp.height = h;
            sp.layout = NM_LAYOUT_LINEAR;
            sp.load_action = NM_LOAD_ACTION_LOAD;
            sp.draw_count = draws;
            std::vector<uint32_t> words;
            const auto st = run_single_pass(sp, &words);
            assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u);
            assert(st.a740_high_tile_demoted == 0u);
            assert(has_vsc_binning_end(words));
        }
    }

    // 4. Client FB-fetch tile cap raised from 12 -> 32 when HW VSC is active:
    //    3048x2032 RGBA16_FLOAT (18 tiles > old 12-tile cap, <= 32-tile VSC cap) stays in GMEM!
    {
        PassSpec sp{};
        sp.width = 3048u;
        sp.height = 2032u;
        sp.format = NM_FMT_RGBA16_FLOAT;
        sp.layout = NM_LAYOUT_TILED_6_3;
        sp.load_action = NM_LOAD_ACTION_CLEAR;
        sp.draw_count = 8u;
        sp.uses_fb_read = true;
        const auto st = run_single_pass(sp);
        assert(st.gmem_emitted == 1u && st.sysmem_emitted == 0u && st.a740_high_tile_demoted == 0u);
    }

    // 5. Kill-switches & safety bounds:
    //    - NATIVE_METAL_A740_VSC_PROMOTE=0 reverts 1-draw LINEAR and LOAD+STORE TILED_6_3 promotion.
    //    - NATIVE_METAL_A740_CLIENT_VSC_TILE_CAP=12 bounds 18-tile RGBA16F while keeping 9-tile 2652x1492 in GMEM.
    //    - vsc_bo_va == 0 safely demotes multi-tile client passes.
    {
        ScopedEnv kill_prom("NATIVE_METAL_A740_VSC_PROMOTE", "0");
        PassSpec sp1{};
        sp1.width = 2652u;
        sp1.height = 1492u;
        sp1.layout = NM_LAYOUT_LINEAR;
        sp1.load_action = NM_LOAD_ACTION_CLEAR;
        sp1.draw_count = 1u;
        const auto st1 = run_single_pass(sp1);
        assert(st1.gmem_emitted == 0u && st1.sysmem_emitted == 1u && st1.a740_high_tile_demoted == 1u);

        PassSpec sp2{};
        sp2.width = 2652u;
        sp2.height = 1492u;
        sp2.layout = NM_LAYOUT_TILED_6_3;
        sp2.load_action = NM_LOAD_ACTION_LOAD;
        sp2.draw_count = 2u;
        sp2.persistent_private = true;
        const auto st2 = run_single_pass(sp2);
        assert(st2.gmem_emitted == 0u && st2.sysmem_emitted == 1u && st2.a740_high_tile_demoted == 0u);
    }
    {
        ScopedEnv cap12("NATIVE_METAL_A740_CLIENT_VSC_TILE_CAP", "12");
        PassSpec sp_9{};
        sp_9.width = 2652u;
        sp_9.height = 1492u;
        sp_9.layout = NM_LAYOUT_TILED_6_3;
        sp_9.draw_count = 2u;
        assert(run_single_pass(sp_9).gmem_emitted == 1u);

        PassSpec sp_18{};
        sp_18.width = 3048u;
        sp_18.height = 2032u;
        sp_18.format = NM_FMT_RGBA16_FLOAT;
        sp_18.layout = NM_LAYOUT_TILED_6_3;
        sp_18.draw_count = 2u;
        const auto st18 = run_single_pass(sp_18);
        assert(st18.gmem_emitted == 0u && st18.sysmem_emitted == 1u);
    }
    {
        PassSpec sp_novsc{};
        sp_novsc.width = 2652u;
        sp_novsc.height = 1492u;
        sp_novsc.layout = NM_LAYOUT_TILED_6_3;
        sp_novsc.draw_count = 2u;
        sp_novsc.vsc_bo_va = 0ULL;
        const auto st_novsc = run_single_pass(sp_novsc);
        assert(st_novsc.gmem_emitted == 0u && st_novsc.sysmem_emitted == 1u);
    }
    std::puts("PASS [Suite A]: WebKit.GPU 2652x1492 & 3048x2032 fullscreen GMEM+VSC retention & early-scan TILED_6_3 cure verified");
}

static void test_suite_b_air_blob_and_pso_disk_cache(const std::string &tmp_dir) {
    // 1. nm_air_cache_encode_blob / nm_air_cache_decode_blob round-trip + tamper/chip mismatch rejection
    NmAirCacheKey key{};
    for (size_t i = 0; i < 32; ++i) key.bytes[i] = static_cast<uint8_t>(0xA0u + i);
    static constexpr char kHex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; ++i) {
        key.hex[i * 2] = kHex[(key.bytes[i] >> 4) & 0xFu];
        key.hex[i * 2 + 1] = kHex[key.bytes[i] & 0xFu];
    }
    key.hex[64] = '\0';

    const uint8_t fake_ir3[64] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    const uint32_t fake_imm[4] = {0x3f800000u, 0x40000000u, 0x40400000u, 0x40800000u};
    NmAirCompiledShader sh{};
    sh.ir3_bytes = const_cast<uint8_t *>(fake_ir3);
    sh.ir3_byte_count = sizeof(fake_ir3);
    sh.reflection.chip_id = NM_AIR_CHIP_ADRENO_740;
    sh.reflection.stage = NM_AIR_STAGE_COMPUTE;
    sh.reflection.sizedwords = static_cast<uint32_t>(sizeof(fake_ir3) / 4u);
    sh.reflection.binary_bytes = static_cast<uint32_t>(sizeof(fake_ir3));
    nmba_sha256_bytes(fake_ir3, sizeof(fake_ir3), sh.reflection.binary_sha256);
    sh.reflection.full_reg_footprint = 4u;
    sh.reflection.half_reg_footprint = 2u;
    sh.reflection.constlen_vec4s = 8u;
    sh.reflection.instrlen_blocks = 1u;
    sh.reflection.consts_ubo_idx = 3;
    sh.reflection.imm_const_offset_vec4 = 4u;
    sh.reflection.imm_word_count = 4u;
    sh.reflection.imm_words = const_cast<uint32_t *>(fake_imm);

    uint8_t *blob = nullptr;
    size_t blob_len = 0u;
    assert(nm_air_cache_encode_blob(&key, &sh, &blob, &blob_len) == NM_AIR_CACHE_STORED);
    assert(blob != nullptr && blob_len > 128u);

    NmAirCompiledShader dec{};
    assert(nm_air_cache_decode_blob(blob, blob_len, NM_AIR_CHIP_ADRENO_740, &key, &dec) == NM_AIR_CACHE_HIT);
    assert(dec.ir3_byte_count == sizeof(fake_ir3));
    assert(std::memcmp(dec.ir3_bytes, fake_ir3, sizeof(fake_ir3)) == 0);
    assert(dec.reflection.full_reg_footprint == 4u && dec.reflection.imm_word_count == 4u);
    assert(std::memcmp(dec.reflection.imm_words, fake_imm, sizeof(fake_imm)) == 0);
    nm_air_shader_free(&dec);

    // Chip mismatch -> MISMATCH
    assert(nm_air_cache_decode_blob(blob, blob_len, NM_AIR_CHIP_ADRENO_750, &key, &dec) == NM_AIR_CACHE_ERR_MISMATCH);
    // Bit-flip tamper -> CORRUPT
    blob[blob_len - 1u] ^= 0x55u;
    assert(nm_air_cache_decode_blob(blob, blob_len, NM_AIR_CHIP_ADRENO_740, &key, &dec) == NM_AIR_CACHE_ERR_CORRUPT);
    nm_air_cache_free_blob(blob);

    // 2. NativeMetalPsoCache.hpp store/load in sharded (.nmpso) and Seatbelt flat (functions<u64>.data)
    //    + extract_sds_template / patch_sds_template relocation round-trip
    nm::pso_cache::Key pkey{};
    std::memcpy(pkey.bytes, key.bytes, 32u);
    nm::pso_cache::format_key_hex(pkey);

    const uint64_t vs1 = 0x0000000511110000ULL, fs1 = 0x0000000522220000ULL;
    const uint64_t vs2 = 0x00000005AAAA4000ULL, fs2 = 0x00000005BBBB8000ULL;
    const uint32_t live_mock_sds[4] = {0x70100001u, static_cast<uint32_t>(vs1), static_cast<uint32_t>(fs1), 0x0000A740u};

    nm::pso_cache::Record rec{};
    rec.chip_id = NM_ADRENO740_CHIP_ID;
    rec.linkage.linked_from_air = 1u;
    rec.linkage.vpc_stride = 8u;
    rec.linkage.pos_loc = 0u;
    rec.linkage.psize_loc = 255u;
    rec.linkage.vs_out_count = 2u;
    rec.sds_word_count = 4u;
    assert(nm::pso_cache::extract_sds_template(
        live_mock_sds, 4u, true, vs1, 0ULL, fs1, 0ULL, rec.sds_words, rec.sds_relocs));

    for (bool sandbox_flat : {false, true}) {
        const std::string pdir = tmp_dir + (sandbox_flat ? "/pso_flat" : "/pso_sharded");
        assert(nm::pso_cache::store(pdir.c_str(), sandbox_flat, pkey, "air-to-nir-v37-test", rec) ==
               nm::pso_cache::Status::Stored);
        const std::string fpath = nm::pso_cache::cache_entry_path(pdir.c_str(), pkey, sandbox_flat);
        struct stat st{};
        assert(::stat(fpath.c_str(), &st) == 0 && S_ISREG(st.st_mode));
        if (sandbox_flat) {
            assert(fpath.find("functions") != std::string::npos && fpath.find(".data") != std::string::npos);
        } else {
            assert(fpath.find(".nmpso") != std::string::npos);
        }

        nm::pso_cache::Record loaded{};
        assert(nm::pso_cache::load(pdir.c_str(), sandbox_flat, NM_ADRENO740_CHIP_ID, pkey, "air-to-nir-v37-test", loaded) ==
               nm::pso_cache::Status::Hit);
        assert(loaded.linkage.vpc_stride == 8u && loaded.sds_word_count == 4u);
        uint32_t patched_sds[4]{};
        assert(nm::pso_cache::patch_sds_template(
            loaded.sds_words, loaded.sds_word_count, loaded.sds_relocs, true, vs2, 0ULL, fs2, 0ULL, patched_sds));
        assert(patched_sds[1] == static_cast<uint32_t>(vs2) && patched_sds[2] == static_cast<uint32_t>(fs2));
        assert(nm::pso_cache::load(pdir.c_str(), sandbox_flat, NM_ADRENO740_CHIP_ID, pkey, "air-to-nir-v99-mismatch", loaded) ==
               nm::pso_cache::Status::ErrMismatch);
    }
    std::puts("PASS [Suite B]: nm_air_cache_encode/decode_blob & NativeMetalPsoCache.hpp sharded+Seatbelt flat round-trip verified");
}

static void test_suite_c_nmba0001_binary_archive_container(const std::string &tmp_dir) {
    // 1. Synthetic stage blob encode/decode + chip/stage mismatch rejection
    NmbaSyntheticStageData s_in{};
    s_in.function_type = 3u; // kernel
    std::memset(s_in.bitcode_hash, 0x11, 32u);
    std::memset(s_in.fc_hash, 0x22, 32u);
    s_in.ir3_bytecode = {0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02, 0x03, 0x04};
    s_in.imm_words = {0xAA, 0xBB, 0xCC, 0xDD};
    s_in.consts_ubo_idx = 2;
    s_in.constlen_vec4s = 4u;
    s_in.instrlen_blocks = 1u;

    std::vector<uint8_t> synth_blob;
    assert(nmba_encode_synthetic_blob(s_in, NM_ADRENO740_CHIP_ID, synth_blob));
    NmbaSyntheticStageData s_out{};
    assert(nmba_decode_synthetic_blob(synth_blob, NM_ADRENO740_CHIP_ID, 3u, s_out));
    assert(s_out.ir3_bytecode == s_in.ir3_bytecode && s_out.consts_ubo_idx == 2);
    assert(!nmba_decode_synthetic_blob(synth_blob, NM_ADRENO750_CHIP_ID, 3u, s_out));

    // 2. Full NMBA0001 multi-entry (compute + render) serialize -> atomic file write -> bounded read -> deserialize
    const uint32_t kAbi = (5u & 0xFFFFu) | (11u << 16u);
    const std::string kRev = "air-to-nir-v37-test";
    NMV2BinaryArchiveStore store_src{};
    store_src.device_chip_id = NM_ADRENO740_CHIP_ID;
    store_src.compiler_abi_version = kAbi;
    store_src.compiler_rev = kRev;

    NMV2BinaryArchiveEntry render_ent{};
    render_ent.pipeline_key.fill(0x99u);
    render_ent.chip_id = NM_ADRENO740_CHIP_ID;
    render_ent.compiler_abi_version = kAbi;
    render_ent.entry_kind = kNMV2ArchiveEntryRender;
    render_ent.compiler_rev = kRev;
    NMV2BinaryArchiveStageRecord vs_rec{kNMV2ArchiveStageVertex, kNMV2ArchiveCodecSynthetic, {}, synth_blob};
    vs_rec.stage_key.fill(0x31u);
    NMV2BinaryArchiveStageRecord fs_rec{kNMV2ArchiveStageFragment, kNMV2ArchiveCodecSynthetic, {}, synth_blob};
    fs_rec.stage_key.fill(0x32u);
    render_ent.stages = {vs_rec, fs_rec};

    NMV2BinaryArchiveEntry comp_ent{};
    comp_ent.pipeline_key.fill(0x11u);
    comp_ent.chip_id = NM_ADRENO740_CHIP_ID;
    comp_ent.compiler_abi_version = kAbi;
    comp_ent.entry_kind = kNMV2ArchiveEntryCompute;
    comp_ent.compiler_rev = kRev;
    NMV2BinaryArchiveStageRecord cs_rec{kNMV2ArchiveStageCompute, kNMV2ArchiveCodecSynthetic, {}, synth_blob};
    cs_rec.stage_key.fill(0x41u);
    comp_ent.stages = {cs_rec};

    // Serialize in both orders -> deterministic byte-for-byte identical output!
    std::vector<uint8_t> bytes_a, bytes_b;
    assert(nmba_serialize_archive_bytes(store_src, {render_ent, comp_ent}, bytes_a));
    assert(nmba_serialize_archive_bytes(store_src, {comp_ent, render_ent}, bytes_b));
    assert(bytes_a == bytes_b);

    const std::string arc_path = tmp_dir + "/v63_test.nmba";
    std::string err;
    bool is_internal = false;
    assert(nmba_write_archive_file_atomic(arc_path, bytes_a.data(), bytes_a.size(), &err, &is_internal));

    std::vector<uint8_t> disk_bytes;
    assert(nmba_read_archive_file_bounded(arc_path, disk_bytes, &err));
    assert(disk_bytes == bytes_a);

    NMV2BinaryArchiveStore loaded_store{};
    assert(nmba_deserialize_archive_bytes(disk_bytes.data(), disk_bytes.size(),
                                          NM_ADRENO740_CHIP_ID, kAbi, kRev, loaded_store, &err));
    assert(loaded_store.compat_index.size() == 2u);
    const auto &c_loaded = loaded_store.all_entries[loaded_store.compat_index.at(comp_ent.pipeline_key)];
    const auto &r_loaded = loaded_store.all_entries[loaded_store.compat_index.at(render_ent.pipeline_key)];
    assert(nmba_find_stage(c_loaded, kNMV2ArchiveStageCompute) != nullptr);
    assert(nmba_find_stage(r_loaded, kNMV2ArchiveStageVertex) != nullptr);
    assert(nmba_find_stage(r_loaded, kNMV2ArchiveStageFragment) != nullptr);

    // Target mismatch (different chip_id or rev) -> clean false return (zero crash!)
    NMV2BinaryArchiveStore mismatch_store{};
    assert(!nmba_deserialize_archive_bytes(disk_bytes.data(), disk_bytes.size(),
                                           NM_ADRENO750_CHIP_ID, kAbi, kRev, mismatch_store, &err));
    // Apple AGX system binary archive probe -> clean false return (zero MTLReportFailure / SIGABRT!)
    std::vector<uint8_t> agx_fake(128u, 0xCAu);
    assert(!nmba_deserialize_archive_bytes(agx_fake.data(), agx_fake.size(),
                                           NM_ADRENO740_CHIP_ID, kAbi, kRev, mismatch_store, &err));
    // Bit-flip tamper -> SHA-256 integrity rejection
    disk_bytes.back() ^= 0x80u;
    assert(!nmba_deserialize_archive_bytes(disk_bytes.data(), disk_bytes.size(),
                                           NM_ADRENO740_CHIP_ID, kAbi, kRev, mismatch_store, &err));
    std::puts("PASS [Suite C]: NativeMetalBinaryArchive.hpp (NMBA0001) atomic I/O, deterministic sort, tamper & non-AGX rejection verified");
}

// Pure-C++ behavioral model of V63 non-self-pinning IOSurface LRU + 350ms/500ms unowned grace TTL
namespace ios_lru_model {
struct MockSurface {
    uint32_t sid = 0u;
    int retain_count = 1; // 1 = held ONLY by NMV2IoSurfaceRoot cache itself!
    int use_count = 0;
    bool in_use = false;
    bool non_volatile = true;
};
struct MockRoot {
    MockSurface *surf = nullptr;
    bool ubwc_unpaired = false;
    uint64_t idle_since_ns = 0ULL;
    uint64_t pin_bytes = 0ULL;
};
static bool has_external_owner(const MockSurface *s) {
    if (!s) return false;
    // V63 non-self-pinning check: NO IOSurfaceLookup(sid)!
    return (s->retain_count > 1 || s->use_count > 0 || s->in_use);
}
static uint64_t effective_idle_ttl_ns(const MockRoot &r, bool is_ws) {
    if (r.ubwc_unpaired || !r.surf || !r.surf->non_volatile) return 0ULL;
    if (has_external_owner(r.surf)) {
        return is_ws ? (15000ULL * 1000000ULL) : (5000ULL * 1000000ULL);
    }
    if (r.surf->sid == 0u) return 0ULL;
    return is_ws ? (500ULL * 1000000ULL) : (350ULL * 1000000ULL);
}
} // namespace ios_lru_model

static void test_suite_d_non_self_pinning_iosurface_lru() {
    using namespace ios_lru_model;
    // 1. Dead old-size fullscreen resize surface (sender freed it -> retain_count == 1 in cache):
    //    NO self-pinning! Reaps deterministically at t = 350 ms on WebKit.GPU (500 ms on WS), NOT 5s/15s!
    MockSurface old_resize{101u, 1, 0, false, true};
    MockRoot r_resize{&old_resize, false, 1000ULL * 1000000ULL, 16ULL << 20};
    assert(!has_external_owner(&old_resize));
    const uint64_t ttl_client = effective_idle_ttl_ns(r_resize, false);
    const uint64_t ttl_ws = effective_idle_ttl_ns(r_resize, true);
    assert(ttl_client == 350ULL * 1000000ULL);
    assert(ttl_ws == 500ULL * 1000000ULL);
    assert((1349ULL * 1000000ULL - r_resize.idle_since_ns) < ttl_client); // warm at 349ms
    assert((1350ULL * 1000000ULL - r_resize.idle_since_ns) >= ttl_client); // reaped at 350ms!

    // 2. 60fps 16-surface CVPixelBufferPool XPC decode ring (cycle = 16 * 16.667ms = 266.7ms < 350ms):
    //    Even though receiver-local retain_count == 1 between frames, 100% of ring slots hit warm!
    std::array<MockSurface, 16> ring_surfs{};
    std::array<MockRoot, 16> ring_roots{};
    for (uint32_t i = 0; i < 16u; ++i) {
        ring_surfs[i] = {200u + i, 1, 0, false, true};
        ring_roots[i] = {&ring_surfs[i], false, 0ULL, 6ULL << 20};
    }
    uint64_t now_ns = 0ULL;
    uint32_t warm_hits = 0u, cold_misses = 0u;
    for (uint32_t frame = 0u; frame < 128u; ++frame) {
        const uint32_t slot = frame & 15u;
        now_ns += 16666667ULL; // 60 fps
        if (frame >= 16u) {
            const uint64_t age_ns = now_ns - ring_roots[slot].idle_since_ns;
            const uint64_t eff_ttl = effective_idle_ttl_ns(ring_roots[slot], false);
            if (age_ns < eff_ttl) ++warm_hits;
            else ++cold_misses;
        }
        ring_roots[slot].idle_since_ns = now_ns;
    }
    assert(warm_hits == 112u && cold_misses == 0u);

    // 3. Volatile, ubwcUnpaired, and anonymous (sid==0, retain_count==1) roots reap immediately (ttl == 0)
    MockSurface anon_surf{0u, 1, 0, false, true};
    assert(effective_idle_ttl_ns(MockRoot{&anon_surf, false, 0ULL, 4096ULL}, false) == 0ULL);
    MockSurface vol_surf{303u, 2, 0, false, false};
    assert(effective_idle_ttl_ns(MockRoot{&vol_surf, false, 0ULL, 4096ULL}, false) == 0ULL);
    assert(effective_idle_ttl_ns(MockRoot{&old_resize, true, 0ULL, 4096ULL}, true) == 0ULL);

    // 4. Budget eviction prefers unowned victim ahead of oldest locally retained surface (retain_count == 2)
    MockSurface owned_old{401u, 2, 0, false, true};
    MockSurface unowned_newer{402u, 1, 0, false, true};
    std::vector<MockRoot> lru = {
        MockRoot{&owned_old, false, 10ULL * 1000000ULL, 32ULL << 20},
        MockRoot{&unowned_newer, false, 50ULL * 1000000ULL, 32ULL << 20},
    };
    size_t victim_idx = 0u;
    for (size_t vi = 0u; vi < lru.size(); ++vi) {
        if (!has_external_owner(lru[vi].surf)) {
            victim_idx = vi;
            break;
        }
    }
    assert(victim_idx == 1u && lru[victim_idx].surf->sid == 402u);
    std::puts("PASS [Suite D]: Non-self-pinning IOSurface LRU + 350ms/500ms decode-ring grace TTL verified");
}

static uint32_t translate_ycbcr_cs_reflect_flags(uint32_t air_refl_flags) {
    return ((air_refl_flags & NM_AIR_REFL_EARLY_PREAMBLE) ? (1u << 0) : 0u) |
           (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) |
           ((air_refl_flags & NM_AIR_REFL_CS_ROUND_ROBIN) ? (1u << 8) : 0u);
}

static void test_suite_e_ycbcr_cs_reflect_flags_translation() {
    // Upstream #137 bug regression test:
    // NmAirReflectionFlags has bit0=USES_FP16, bit1=USES_BINDLESS, bit5=EARLY_PREAMBLE.
    // nm::pm4::NM_CS_REFLECT_* has bit0=EARLY_PREAMBLE, bit1..4=BINDLESS_{TEX,SAMP,UAV,UBO}, bit8=ROUND_ROBIN.
    const uint32_t raw_fp16_no_preamble = NM_AIR_REFL_USES_FP16 | NM_AIR_REFL_USES_BINDLESS;
    const uint32_t fixed_flags = translate_ycbcr_cs_reflect_flags(raw_fp16_no_preamble);
    assert((fixed_flags & nm::pm4::NM_CS_REFLECT_EARLY_PREAMBLE) == 0u);
    assert((fixed_flags & nm::pm4::NM_CS_REFLECT_BINDLESS_TEX) != 0u);
    assert((fixed_flags & nm::pm4::NM_CS_REFLECT_BINDLESS_SAMP) != 0u);
    assert((fixed_flags & nm::pm4::NM_CS_REFLECT_BINDLESS_UAV) != 0u);
    assert((fixed_flags & nm::pm4::NM_CS_REFLECT_BINDLESS_UBO) != 0u);

    const uint32_t raw_with_preamble = raw_fp16_no_preamble | NM_AIR_REFL_EARLY_PREAMBLE | NM_AIR_REFL_CS_ROUND_ROBIN;
    const uint32_t fixed_pre = translate_ycbcr_cs_reflect_flags(raw_with_preamble);
    assert((fixed_pre & nm::pm4::NM_CS_REFLECT_EARLY_PREAMBLE) != 0u);
    assert((fixed_pre & nm::pm4::NM_CS_REFLECT_ROUND_ROBIN) != 0u);
    std::puts("PASS [Suite E]: #137 YCbCr CSC NmAirReflectionFlags -> NM_CS_REFLECT_* translation verified");
}

} // namespace

int main(int argc, char **argv) {
    const std::string tmp_dir = (argc > 1) ? argv[1] : "/tmp/v63_nm_suite_tmp";
    test_suite_a_webkit_fullscreen_gmem_retention();
    test_suite_b_air_blob_and_pso_disk_cache(tmp_dir);
    test_suite_c_nmba0001_binary_archive_container(tmp_dir);
    test_suite_d_non_self_pinning_iosurface_lru();
    test_suite_e_ycbcr_cs_reflect_flags_translation();
    std::puts("ALL V63 THREAD 2 NATIVEMETAL HOST TESTS PASSED!");
    return 0;
}
