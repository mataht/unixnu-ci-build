#include <cstdlib>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "native_metal/command_batch.h"
#include "pm4_a740/ib_writer.hpp"
#include "pm4_a740/descriptors_a740.h"
#include "pm4_a740/pm4_a740_cabi.h"
#include "pm4_a740/ubwc_a740.h"
NmResourceDescriptor make_res(uint64_t id, uint16_t kind, uint64_t va, uint64_t size,
                              uint64_t as_gen, uint16_t fmt = NM_FMT_NONE,
                              uint32_t w = 0, uint32_t h = 0, uint32_t stride = 0,
                              uint16_t layout = NM_LAYOUT_LINEAR) {
    NmResourceDescriptor d{};
    d.token.id = id;
    d.token.generation = 1;
    d.token.kind = kind;
    d.gpu_addr.va = va;
    d.gpu_addr.address_space_generation = as_gen;
    d.gpu_addr.size_bytes = size;
    d.gpu_addr.align_bytes = 4096;
    d.visibility.coherency_mode = NM_COHERENCY_OWNED_COHERENT;
    d.visibility.cpu_access_mask = 3;
    d.visibility.gpu_access_mask = 3;
    d.layout = layout;
    d.pixel_format = fmt;
    d.width = w;
    d.height = h;
    d.stride_bytes = stride;
    return d;
}

std::vector<uint8_t> build_batch(uint64_t as_gen,
                                 const std::vector<NmCommandRecord> &cmds,
                                 const std::vector<NmResourceDescriptor> &ress,
                                 const std::vector<NmRelocEntry> &rels,
                                 const std::vector<NmFenceDependency> &fences,
                                 const std::vector<uint8_t> &payload) {
    NmCommandBatchHeader hdr{};
    hdr.magic = NM_COMMAND_BATCH_MAGIC;
    hdr.abi_major = NM_COMMAND_BATCH_ABI_MAJOR;
    hdr.abi_minor = NM_COMMAND_BATCH_ABI_MINOR;
    hdr.header_bytes = sizeof(NmCommandBatchHeader);
    hdr.feature_bits = 1;
    hdr.backend_kind = NM_BACKEND_LINUX_MSM;
    hdr.flags = NM_BATCH_FLAG_RELEASE_NO_SAMPLING;
    hdr.address_space_generation = as_gen;
    hdr.batch_id = 100;
    hdr.command_count = static_cast<uint32_t>(cmds.size());
    hdr.resource_count = static_cast<uint32_t>(ress.size());
    hdr.reloc_count = static_cast<uint32_t>(rels.size());
    hdr.fence_count = static_cast<uint32_t>(fences.size());

    uint32_t off = sizeof(NmCommandBatchHeader);
    hdr.commands_offset = off;
    hdr.commands_bytes = hdr.command_count * static_cast<uint32_t>(sizeof(NmCommandRecord));
    off += hdr.commands_bytes;

    hdr.resources_offset = off;
    hdr.resources_bytes = hdr.resource_count * static_cast<uint32_t>(sizeof(NmResourceDescriptor));
    off += hdr.resources_bytes;

    hdr.relocs_offset = off;
    hdr.relocs_bytes = hdr.reloc_count * static_cast<uint32_t>(sizeof(NmRelocEntry));
    off += hdr.relocs_bytes;

    hdr.fences_offset = off;
    hdr.fences_bytes = hdr.fence_count * static_cast<uint32_t>(sizeof(NmFenceDependency));
    off += hdr.fences_bytes;

    hdr.payload_offset = off;
    hdr.payload_bytes = static_cast<uint32_t>(payload.size());
    off += hdr.payload_bytes;
    hdr.total_bytes = off;

    std::vector<uint8_t> out(off, 0);
    std::memcpy(out.data(), &hdr, sizeof(hdr));
    if (!cmds.empty()) std::memcpy(out.data() + hdr.commands_offset, cmds.data(), hdr.commands_bytes);
    if (!ress.empty()) std::memcpy(out.data() + hdr.resources_offset, ress.data(), hdr.resources_bytes);
    if (!rels.empty()) std::memcpy(out.data() + hdr.relocs_offset, rels.data(), hdr.relocs_bytes);
    if (!fences.empty()) std::memcpy(out.data() + hdr.fences_offset, fences.data(), hdr.fences_bytes);
    if (!payload.empty()) std::memcpy(out.data() + hdr.payload_offset, payload.data(), hdr.payload_bytes);

    uint32_t crc = nm_command_batch_compute_checksum(out.data(), out.size());
    std::memcpy(out.data() + offsetof(NmCommandBatchHeader, checksum), &crc, sizeof(crc));
    return out;
}

// Test adapter; make_res/build_batch are extracted from the actual V66 host test.
int main() {
    constexpr uint64_t gen=55u; constexpr uint32_t w=2048u,h=2048u;
    NmA740Tiled63Layout tiled{};
    assert(nm_a740_compute_tiled63_layout(w,h,NM_FMT_BGRA8_UNORM,1u,1u,&tiled)==NM_EMIT_OK);
    for (uint32_t count : {1u,3u,4u,5u,6u,7u,8u,9u,10u,11u,12u,13u}) {
        std::vector<NmResourceDescriptor> ress={
            make_res(10,NM_RES_SHADER_BINARY,0x170000000ULL,4096u,gen),
            make_res(11,NM_RES_SHADER_BINARY,0x170010000ULL,4096u,gen),
            make_res(12,NM_RES_TEXTURE_2D,0x171000000ULL,tiled.total_bo_bytes,gen,NM_FMT_BGRA8_UNORM,w,h,tiled.pixel_pitch,NM_LAYOUT_TILED_6_3)};
        std::vector<uint8_t> payload; std::vector<NmCommandRecord> cmds;
        auto append=[&](const auto &v) { uint32_t off=payload.size(); const auto *p=reinterpret_cast<const uint8_t *>(&v); payload.insert(payload.end(),p,p+sizeof(v)); return off; };
        NmRenderPassBeginPayload rp{}; rp.color_count=1; rp.render_width=w; rp.render_height=h; rp.sample_count=1; rp.render_mode=NM_RENDER_MODE_GMEM;
        auto &a=rp.colors[0]; a.va=ress[2].gpu_addr.va; a.size_bytes=tiled.total_bo_bytes; a.width=w; a.height=h;
        a.stride_bytes=tiled.pixel_pitch; a.array_pitch_bytes=tiled.layer_size; a.pixel_format=NM_FMT_BGRA8_UNORM; a.layout=NM_LAYOUT_TILED_6_3;
        a.load_action=NM_LOAD_ACTION_LOAD; a.store_action=NM_STORE_ACTION_STORE;
        NmA740GmemTilePlan plan{}; assert(nm_a740_plan_gmem_tiles(&rp,&plan)==NM_EMIT_OK && plan.total_tiles>=3u);
        NmCommandRecord b{}; b.opcode=NM_CMD_BEGIN_PASS; b.flags=NM_CMD_FLAG_IN_UNSPLITTABLE_PASS; b.pass_id=1; b.resource_start=2; b.resource_count=1;
        b.payload_offset=append(rp); b.payload_bytes=sizeof(rp); b.inline_args[0]=b.inline_args[1]=1; cmds.push_back(b);
        NmRenderPipelinePayload p{}; p.vs_va=ress[0].gpu_addr.va; p.fs_va=ress[1].gpu_addr.va; p.vs_instrlen=p.fs_instrlen=1;
        p.vs_constlen_vec4s=p.fs_constlen_vec4s=4; p.vs_full_regs=p.fs_full_regs=4; p.mrt0_format=NM_FMT_BGRA8_UNORM;
        p.color_write_mask=15; p.sample_count=1; p.vs_out_count=1; p.pos_loc=0;
        p.vfd_vertex_regid=p.vfd_instance_regid=p.ps_ij_persp_pixel_regid=0xFC; p.ps_output_regid=0;
        NmCommandRecord bind{}; bind.opcode=NM_CMD_BIND_RENDER_PIPELINE; bind.flags=NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
        bind.pass_id=1; bind.resource_count=2; bind.payload_offset=append(p); bind.payload_bytes=sizeof(p); cmds.push_back(bind);
        for(uint32_t i=0;i<count;++i) { NmCommandRecord d{}; d.opcode=NM_CMD_DRAW_PRIMITIVES; d.flags=NM_CMD_FLAG_IN_UNSPLITTABLE_PASS;
            d.pass_id=1; d.inline_args[0]=NM_PRIM_TRIANGLE_LIST; d.inline_args[1]=3ULL<<32; d.inline_args[2]=1; cmds.push_back(d); }
        NmCommandRecord e{}; e.opcode=NM_CMD_END_PASS; e.flags=NM_CMD_FLAG_IN_UNSPLITTABLE_PASS; e.pass_id=1; e.inline_args[0]=1; cmds.push_back(e);
        auto input=build_batch(gen,cmds,ress,{}, {},payload);
        nm::pm4::IbLimits lim{}; lim.chip_id=NM_ADRENO740_CHIP_ID; lim.max_dwords_per_ib=65536; lim.enable_gmem_ib2=true;
        lim.vsc_bo_va=NM_ADRENO740_VA_START+0x09000000ULL; lim.vsc_bo_bytes=NM_A740_VSC_MIN_BO_BYTES;
        nm::pm4::SegmentedBatch out; nm_pm4_a740_reset_pass_emit_stats();
        assert(nm::pm4::emit_command_batch(input.data(),input.size(),gen,lim,out)==NM_EMIT_OK);
        NmPm4PassEmitStats stats{}; nm_pm4_a740_get_pass_emit_stats(&stats);
        unsigned vsc=0;
        for(size_t i=0;i<out.words.size();) { uint32_t hdr=out.words[i],type=hdr>>28, n=type==4?(hdr&0x7F):(hdr&0x7FFF);
            assert((type==4||type==7)&&i+1+n<=out.words.size());
            if(type==7 && ((hdr>>16)&0x7F)==CP_SET_MARKER && n>=1 &&
               out.words[i+1]==A6XX_CP_SET_MARKER_0_MODE(RM6_BIN_VISIBILITY)) ++vsc;
            i+=n+1;
        }
        assert(stats.gmem_emitted+stats.sysmem_emitted==1u);
        const char *flag = std::getenv("NM_A740_DIAG_SHORT_TILED_SYSMEM");
        const bool diag = flag && std::strcmp(flag, "1") == 0;
        const bool gmem = count >= (diag ? 12u : 4u);
        assert((stats.gmem_emitted == 1u) == gmem);
        assert((vsc > 0u) == gmem && (!out.ib2_patches.empty()) == gmem);
        std::printf("ROUTE_CASE {\"draws\":%u,\"tiles\":%u,\"gmem\":%llu,\"sysmem\":%llu,\"vsc_binning_markers\":%u,\"ib2_patches\":%zu}\n",count,plan.total_tiles,
            (unsigned long long)stats.gmem_emitted,(unsigned long long)stats.sysmem_emitted,vsc,out.ib2_patches.size());
        std::fflush(stdout);
    }
}
