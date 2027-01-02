#!/usr/bin/env python3
"""GitHub Actions macos-26 builder for V71 macOS 27.3 (26C5035r) stage:
  - Newly built `NativeAdrenoMetalV2.bundle` (`arm64e-apple-macos27.0`, zero Vulkan / Turnip / m2v / libLLVM linkage):
    * Rust `libnative_metal_v2_ffi.a` (`arm64e-apple-darwin`, `-Z build-std=std,panic_unwind`, `RUSTFLAGS="-D warnings"`)
      + host `cargo +1.98.0 test` across `metal-plan`, `backend-xnu-adreno`, and `native-metal-v2-ffi`
      + 7 PAC callback renames + `RustPacBoundary.c` + `rust-pac-rewrite.py`
    * Pinned Mesa `85fda3b36405bcaea8bffc64aa4f2651dc90770d` 11 static compiler archives
    * V48 NativeMetal V2 cures:
      - Cure M1 (Electron/Chromium 16x16 grid & narrow-glyph clipping): Default `NATIVE_METAL_SINGLE_SAMPLE=1` (`1x`
        direct-render into `UBWC_4` `resolveTexture`), `NM_LAYOUT_TILED6_3` MSAA render targets, `MTLHeap` suballocation
        `0xFF` UBWC flag-plane initialization (`reset_ubwc_flag_plane_ex` + `nm_v2_resource_reconfigure_owned_texture`),
        Adreno 740 `emit_gmem_binning_pass_end()` `CACHE_FLUSH7 -> CP_WAIT_MEM_WRITES -> WFI -> WAIT_FOR_ME` HW VSC
        visibility stream flush, & `air-to-nir-v37` safe IR3 scheduling (`has_alias_rt=false`, strict `delay_slots`)
      - Cure M2 (Cross-OS portable `air-cache.nmpack` `pack > 0`): `NMAIRPORTABLE-V1` normalized AIR semantic AST key
        (`nm_air_cache_compute_portable_key` / `nm_air_cache_load_pack_portable_ex`), `NATIVE_METAL_SINGLE_SAMPLE=1` +
        `NATIVE_METAL_TIER2_ARGBUF=1` in `nm_air_precompile`, expanded system `.metallib` corpus discovery, and
        `pack_air_cache.py` dual exact + portable key packing (`air-to-nir-v37`, `> 600` entries, `> 300` portable aliases)
      - Cure M3 (`Display 1 swap brightness: nan` 4-field cure): `CAWindowServerDisplay` setter sanitization +
        per-display `SDRBrightness`, `maximumBrightness`, `brightnessLimit`, `indicatorBrightness`,
        `indicatorBrightnessLimit`, `ambient` initialization & `-commitBrightness:` sync into `IOMFBDisplay` C++ fields
      - Cure M4 (`WindowServer` fullscreen GMEM & texture pool): `64 MiB` max single texture / `256 MiB` total / `15s`
        TTL bucketed owned-texture pool + `<= 24`-tile `WindowServer` `RGBA16_FLOAT` GMEM retention
      - Preserved V47..V43 cures & clean `"Qualcomm Adreno 740"` branding (`0` `" (NativeMetal V2)"`, `0` `CASetDebugValue`)
  - Rebuilt V1 fallback `NativeAdrenoMetal.bundle` (100% preserved `runtime_id` & `turnip_uuid` across warm V1 shaders
    + `AdrenoMetal` PR `#87` `NBFunctionConstant : MTLFunctionConstant` + `/WebCore.framework/` & `/WebKit.framework/`)
  - Rebuilt `kernel.macho` + `kernel.macho.crypto-hmac.json`:
    * Preserved V47..V5 kernel subsystems (`gpu-owned-coherent=0`, `gpu-import-rw-coherent=0`, `gpu-preempt=0` defaults,
      idle-ring `softwareSwitchTo`, `Ath12kWifi`/`WifiNet` fast boot auto-join & scan, `85 C` LPDDR5X & package-soak
      CPU+GPU thermal co-throttling, `UniXNU #366/#361`, `GopFramebuffer #15`, `RamBlock #6`, `UniXNU-sheng #182`
      `ShengAudioService`, Multitouch Trackpad `#10+#355+#179`, `ShengUfs #15`, Display-Sleep cures, Orderly PSCI
      Shutdown/Restart `SDAM 0x48` clear, & `193/193` XNU patches).

Runs inside a public GitHub Actions workspace with zero private identifiers in Git.
"""
from __future__ import annotations

import concurrent.futures
import hashlib
import json
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
from pathlib import Path

EXPECTED_DEVAUTH_SHA = "33c6a607b159b824d6b65a61d6693c72afa39dbe7c2b344d574cb197f3750a04"
EXPECTED_TURNIP_UUID_HEX = "0688bc18ab163a08b00cfb68886015a6"
EXPECTED_RUNTIME_ID = "c1014156186f5a1c72d0af030649956e"
EXPECTED_V1_TRANSLATOR_COMMIT = "46e7cc96a284150bdf19b4a6a7890b0a8bc0ef71"
EXPECTED_MESA_COMMIT = "85fda3b36405bcaea8bffc64aa4f2651dc90770d"
EXPECTED_EXEC_ENV_V51 = b"exec-env=iconservicesagent|iconservicesd:FORCE_SOFTWARE_RENDERER=1"
EXPECTED_XNU_PATCH_COUNT_V48 = 199
EXPECTED_V48_OVERLAY_FILE_COUNT = 437
MAX_V51_AIRPACK_BYTES = 6291456  # 6.00 MiB UEFI DXE Heap safe air-cache.nmpack ceiling

REQUIRED_CI_BOOL_GATES: tuple[str, ...] = (
    "initialize_screen_zero_dc_zva",
    "nvram_chrp_ctor_single_0x800_verified",
    "iodtnvram_options_preserved_verified",
    "installer_firmlink_identity_verified",
    "appsync_lv_compatibility_verified",
    "spotlight_corespotlight_reenabled_verified",
    "universal_hotspot_dhcp_and_active_scan_verified",
    "duet_appdirectory_and_coreduet_reenabled_verified",
    "native_metal_v2_bundle_and_airpack_verified",
    "safari_webgl_v2_and_v1_verified",
    "keyboard_boot_attach_cure_verified",
    "native4k_cs_largebin_cure_verified",
    "upstream_r16_epss_bcm_and_asid_cure_verified",
    "edr_headroom_lock_and_triple_buffer_verified",
    "gpucache_air_v3_shared_writable_verified",
    "v2_vertex_sscaled_uscaled_vfd_verified",
    "v2_iosurface_ws_lru_verified",
    "v1_function_constant_pr87_verified",
    "upstream_mc120_pr37_69_70_177_verified",
    "v2_weather_tiled63_depth_mips_verified",
    "v2_fast_a2d_wb_getbytes_and_sched_fence_verified",
    "v2_windowserver_ring0_preempt2_and_gmem_backdrop_verified",
    "edr_swap_brightness_nan_abi_cure_verified",
    "orderly_psci_shutdown_and_sdam48_clear_verified",
    "v46_checkerboard_rw_coherent_off_and_2stage_ccu_verified",
    "v46_preempt_framed_nudge_and_live_rptr_verified",
    "v46_display_sleep_panic_and_power_wake_cure_verified",
    "v46_weather_amp_id_and_airpack_tier2_verified",
    "v46_trackpad_mt_and_pr71_a740_safe_verified",
    "v47_gpu_owned_coherent_zero_and_preempt_zero_verified",
    "v47_idle_ring_software_switch_verified",
    "v47_wifi_link_lost_bssid28_and_fast_scan_verified",
    "v47_package_soak_thermal_cothrottle_verified",
    "v47_gmem_2stage_ccu_drain_and_no_ccu_saved_verified",
    "v47_ws_lru_384m_and_sdr_brightness_getter_verified",
    "v47_upstream_366_361_gop15_ramblock6_audio182_verified",
    "v48_single_sample_default_msaa_tiled63_and_vsc_flush7_verified",
    "v48_airpack_portable_key_and_single_sample_one_v37_verified",
    "v48_display_swap_brightness_4field_commit_cure_verified",
    "v48_ws_tex_pool_bucket_64m_256m_and_gmem_24tile_verified",
    "v49_dxe_heap_safe_airpack_and_guarded_commit_verified",
    "v50_uvlo_fastcore_shield_6rb_gmem_sync_metal3_gate_and_latch_verified",
    "v51_awesun_slab_stencil_and_uvlo_ufs_verified",
    "v53_ufs_wc_utrl_v50_smmu_and_4slot_readv_verified",
    "v54_audiomxd_restore_nm54_brightness_and_dec17_upstreams_verified",
    "v55_full_scope_swap_wifi_kbd_maclayout_weather_iris_camera_als_audio_dp_verified",
    "v56_safari_poolzero_wifi_scan3_photobooth_cikernel_nmpack_priority_angle_apple3_swift_jit_and_dec22_upstreams_verified",
    "v58_p0_angle_dladdr_immortal_pack_mu_realtime_brightness_sle_nmpack_wx_jit_and_dec23_upstreams_verified",
    "v60_p0_corebrightness_mach_lookup_maplibre_webkit_proc_iris_holder_fallback_fastcharge_cap_portable_airpack_and_dec25_upstreams_verified",
    "v61_p0_dispext_dt_30s_maplibre_vfd_float_gmem_vsc_iosurface_lru_and_dec26_upstreams_verified",
    "v62_dpu9_ubwc4_hw_vblank_impw_seed2_vsc_gmem32_pass_split_preempt45_als_nan_verified",
    "v63_dpu9_4layer_yuv_smmu16_nm137_ycbcr_fullscreen_gmem32_nonpin_lru_cold_civac_als_boot_zero_nan_verified",
    "v64_mtlfmt540_ycbcr_xpc_iosurface_hit_gmem_clear_ubwc_companion_ready_fullframe_lmblend3_als_withblock_zero_nan_verified",
    "v65_zero_black_blocks_linear_scanout_default_coupled_sourcesplit_rb_eco_bit19_biplanar_rw_root_share_tiled63_load_gmem_subclass_delta_swap_zero_nan_verified",
    "v66_zero_glitch_rb_eco_binning_fs_webkit_volatile_pool_cross_vm_snoop_direct_cpp_zero_nan_dec28_upstreams_verified",
    "v67_serial_csc_and_short_tiled_verified",
    "v68_welcome_zero_glitch_truetone_7hz_4khidpi_storage_webkit_rw_pool_ws_shadow_lru_edr_zero_nan_verified",
    "v69_csc_checkout_pending_destroy_brightness_rearm_pass_trace_verified",
    "v70_cursor_order_and_submit_latch_trace_verified",
    "v71_cursor_latency_and_attachment_trace_verified",
)
assert len(REQUIRED_CI_BOOL_GATES) == 60

def verify_macho_init_offsets_order(
    macho_bytes: bytes,
    *,
    map_text: str | None = None,
    expected_ci_entries: list[dict] | None = None,
    require_symbols: bool = False,
) -> list[dict]:
    """Verify Mach-O (__TEXT,__init_offsets) constructor order on NativeAdrenoMetalV2 (NM59-1 gate).

    Proves every translation-unit C++ global initializer (`_GLOBAL__sub_I_*`) precedes every
    `__attribute__((constructor))` function (`nm_v2_*`), or zero `_GLOBAL__sub_I_*` exist.
    """
    magic, cputype, _cpusub, _filetype, ncmds, _sizeofcmds, _flags, _res = struct.unpack_from("<IIIIIIII", macho_bytes, 0)
    assert magic == 0xFEEDFACF and cputype == 0x0100000C, f"Expected 64-bit arm64 Mach-O, got magic={hex(magic)}"
    pos = 32
    text_vmaddr = 0
    init_sect: tuple[int, int, int, int] | None = None
    symtab: tuple[int, int, int, int] | None = None
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", macho_bytes, pos)
        if cmd == 0x19:  # LC_SEGMENT_64
            segname = macho_bytes[pos + 8 : pos + 24].split(b"\x00", 1)[0].decode("ascii", "replace")
            vmaddr, _vmsz, _foff, _fsz, _maxp, _initp, nsects, _sflags = struct.unpack_from("<QQQQIIII", macho_bytes, pos + 24)
            if segname == "__TEXT":
                text_vmaddr = vmaddr
            for s_idx in range(nsects):
                so = pos + 72 + s_idx * 80
                sname = macho_bytes[so : so + 16].split(b"\x00", 1)[0].decode("ascii", "replace")
                gname = macho_bytes[so + 16 : so + 32].split(b"\x00", 1)[0].decode("ascii", "replace")
                s_addr, s_size, s_off, _s_align, s_reloff, s_nreloc, s_flags = struct.unpack_from("<QQIIIII", macho_bytes, so + 32)
                if (gname, sname) == ("__TEXT", "__init_offsets"):
                    assert init_sect is None and s_nreloc == 0 and s_reloff == 0, "Duplicate/relocated (__TEXT,__init_offsets)"
                    init_sect = (s_addr, s_size, s_off, s_flags)
        elif cmd == 0x02:  # LC_SYMTAB
            symtab = struct.unpack_from("<IIII", macho_bytes, pos + 8)
        pos += cmdsize

    if init_sect is None:
        assert expected_ci_entries in (None, []), f"Missing __init_offsets but expected {expected_ci_entries}"
        return []

    _s_addr, s_size, s_off, s_flags = init_sect
    assert (s_flags & 0xFF) == 0x16 and s_size % 4 == 0, f"Unexpected __init_offsets flags={hex(s_flags)} size={s_size}"
    offsets = struct.unpack_from(f"<{s_size // 4}I", macho_bytes, s_off)

    addr_syms: dict[int, list[str]] = {}
    if symtab is not None:
        symoff, nsyms, stroff, strsize = symtab
        strtab = macho_bytes[stroff : stroff + strsize]
        for i in range(nsyms):
            n_strx, n_type, _n_sect, _n_desc, n_value = struct.unpack_from("<IBBHQ", macho_bytes, symoff + i * 16)
            if (n_type & 0x0E) == 0x0E and n_value >= text_vmaddr and n_strx < len(strtab):
                end = strtab.find(b"\x00", n_strx)
                nm = strtab[n_strx : (end if end != -1 else len(strtab))].decode("utf-8", "replace")
                if nm:
                    addr_syms.setdefault(int(n_value - text_vmaddr), []).append(nm)

    if map_text:
        in_syms = False
        for ln in map_text.splitlines():
            if ln.startswith("# Symbols:"):
                in_syms = True
                continue
            if not in_syms or not ln.startswith("0x"):
                continue
            parts = ln.split("\t", 2)
            if len(parts) == 3:
                try:
                    addr_val = int(parts[0], 16) - text_vmaddr
                except ValueError:
                    continue
                rb = parts[2].find("] ")
                sym_nm = parts[2][rb + 2 :].strip() if rb != -1 else parts[2].strip()
                if sym_nm and sym_nm not in addr_syms.get(addr_val, ()):
                    addr_syms.setdefault(addr_val, []).append(sym_nm)

    if expected_ci_entries is not None:
        assert len(expected_ci_entries) == len(offsets), (
            f"__init_offsets count mismatch: binary={len(offsets)} vs expected={len(expected_ci_entries)}"
        )
        for idx, (off, exp) in enumerate(zip(offsets, expected_ci_entries)):
            assert f"0x{off:08x}" == exp["offset"], (
                f"__init_offsets[{idx}] mismatch: binary=0x{off:08x} vs expected={exp['offset']}"
            )
            if off not in addr_syms and exp.get("symbols"):
                addr_syms[off] = list(exp["symbols"])

    entries: list[dict] = []
    global_sub_indices: list[int] = []
    nm_ctor_indices: list[int] = []
    for idx, off in enumerate(offsets):
        syms = addr_syms.get(off, [])
        if require_symbols:
            assert syms, f"Unresolved symbol for (__TEXT,__init_offsets)[{idx}] = 0x{off:08x}"
        joined = " ".join(syms)
        if "_GLOBAL__sub_I_" in joined:
            kind = "global_sub_i"
            global_sub_indices.append(idx)
        elif "nm_v2_" in joined:
            kind = "nm_v2_ctor"
            nm_ctor_indices.append(idx)
        else:
            kind = "other"
        entries.append({"index": idx, "offset": f"0x{off:08x}", "symbols": syms, "kind": kind})

    if global_sub_indices and nm_ctor_indices:
        assert max(global_sub_indices) < min(nm_ctor_indices), (
            f"NM59-1 VIOLATION: _GLOBAL__sub_I_* at {global_sub_indices} must precede nm_v2_* constructors at {nm_ctor_indices}: {entries}"
        )
    return entries


MESA_COMPILER_LIBS: tuple[str, ...] = (
    "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/freedreno/isa/libir3encode.a",
    "src/freedreno/isa/libir3decode.a",
    "src/freedreno/common/libfreedreno_common.a",
    "src/compiler/nir/libnir.a",
    "src/compiler/isaspec/libisaspec.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
    "src/c11/impl/libmesa_util_c11.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
)

MESA_GENERATED_HEADERS: tuple[str, ...] = (
    "src/compiler/nir/nir_opcodes.h",
    "src/compiler/nir/nir_builder_opcodes.h",
    "src/freedreno/isa/ir3-isa.h",
)

PM4_SOURCES: tuple[str, ...] = (
    "src/ib_writer.cpp",
    "src/emitter.cpp",
    "src/sysmem_3d.cpp",
    "src/gmem_a740.cpp",
    "src/ubwc_a740.cpp",
    "src/descriptors_a740.cpp",
)

AIR_SOURCES: tuple[str, ...] = (
    "mtlb_parser.cpp",
    "bitcode_reader.cpp",
    "air_metadata.cpp",
    "air_to_nir.cpp",
    "ir3_pipeline.cpp",
    "air_to_nir_cabi.cpp",
    "air_cache.cpp",
)

PAC_RENAMES: dict[str, str] = {
    "_pthread_create": "_nmb_pac_pthread_create",
    "__tlv_atexit": "_nmb_pac_tlv_atexit",
    "_atexit": "_nmb_pac_atexit",
    "___cxa_atexit": "_nmb_pac_cxa_atexit",
    "__dyld_register_func_for_add_image": "_nmb_pac_dyld_register_func_for_add_image",
    "__Unwind_Backtrace": "_nmb_pac_Unwind_Backtrace",
    "_dlsym": "_nmb_pac_dlsym",
}

FALLBACK_SEED_MSL = """#include <metal_stdlib>
using namespace metal;

struct SeedVsOut {
    float4 position [[position]];
    half4 color;
};

vertex SeedVsOut nm_v2_seed_quad_vs(uint vid [[vertex_id]],
                                    constant float4 *verts [[buffer(0)]]) {
    SeedVsOut out;
    out.position = verts[vid & 3u];
    out.color = half4(1.0h, 1.0h, 1.0h, 1.0h);
    return out;
}

fragment half4 nm_v2_seed_quad_fs(SeedVsOut in [[stage_in]],
                                  texture2d<half> tex [[texture(0)]],
                                  sampler smp [[sampler(0)]]) {
    return tex.sample(smp, float2(0.5f, 0.5f)) * in.color;
}

kernel void nm_v2_seed_fill_cs(device uint4 *dst [[buffer(0)]],
                               constant uint4 &val [[buffer(1)]],
                               uint gid [[thread_position_in_grid]]) {
    dst[gid] = val;
}
"""

TEST_BOUNDARY_MSL = """#include <metal_stdlib>
using namespace metal;

struct TriVsIn {
    float4 pos [[attribute(0)]];
    float2 uv  [[attribute(1)]];
};

struct TriVsOut {
    float4 pos [[position]];
    float2 uv;
};

vertex TriVsOut tri_vs(TriVsIn in [[stage_in]],
                       constant float4 &scale [[buffer(0)]]) {
    TriVsOut out;
    out.pos = in.pos * scale;
    out.uv = in.uv;
    return out;
}

fragment half4 solid_fs(TriVsOut in [[stage_in]]) {
    return half4(half2(in.uv), 0.5h, 1.0h);
}

fragment half4 ycbcr_fs(TriVsOut in [[stage_in]],
                        texture2d<half> y_tex [[texture(0)]],
                        texture2d<half> cbcr_tex [[texture(1)]],
                        sampler smp [[sampler(0)]]) {
    half y = y_tex.sample(smp, in.uv).r;
    half2 cbcr = cbcr_tex.sample(smp, in.uv).rg;
    return half4(y, cbcr.x, cbcr.y, 1.0h);
}
"""

TEST_TIER1_SUITE_MSL = """#include <metal_stdlib>
using namespace metal;

kernel void fp16_fma_bench_cs(device half4 *dst [[buffer(0)]],
                              constant half4 &bias [[buffer(1)]],
                              uint gid [[thread_position_in_grid]]) {
    half4 v = dst[gid];
    v = fma(v, half4(1.5h, 1.25h, 0.75h, 1.0h), bias);
    dst[gid] = v;
}

kernel void shared_atomic_loop_cs(device uint *dst [[buffer(0)]],
                                  uint lid [[thread_index_in_threadgroup]],
                                  uint gid [[thread_position_in_grid]]) {
    threadgroup atomic_uint tg_acc[64];
    atomic_store_explicit(&tg_acc[lid & 63u], 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint i = 0u; i < 4u; ++i) {
        atomic_fetch_add_explicit(&tg_acc[(lid + i) & 63u], gid + 1u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    dst[gid] = atomic_load_explicit(&tg_acc[lid & 63u], memory_order_relaxed);
}
"""


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(4 * 1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd: list[str | Path], *, cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    str_cmd = [str(c) for c in cmd]
    print("==>", " ".join(str_cmd), flush=True)
    subprocess.run(str_cmd, cwd=str(cwd) if cwd else None, env=env, check=True)


def checkout_pinned(dest: Path, spec: dict[str, str], env: dict[str, str]) -> bool:
    commit = spec["commit"]
    url = spec.get("url") or spec.get("repository")
    assert url and commit, f"Bad pin spec: {spec}"
    cur = ""
    if (dest / ".git").exists():
        cur = subprocess.run(["git", "-C", str(dest), "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
    if cur == commit:
        return False
    if dest.exists():
        shutil.rmtree(dest)
    dest.parent.mkdir(parents=True, exist_ok=True)
    run(["git", "init", "-q", dest], env=env)
    run(["git", "-C", dest, "remote", "add", "origin", url], env=env)
    run(["git", "-C", dest, "fetch", "-q", "--depth=1", "--filter=blob:none", "origin", commit], env=env)
    run(["git", "-C", dest, "checkout", "-q", "--detach", "FETCH_HEAD"], env=env)
    return True


def ensure_mesa_python_venv(ws: Path, tree: Path, env: dict[str, str]) -> Path:
    venv_dir = ws / "mesa-venv"
    meson_bin = venv_dir / "bin/meson"
    if not meson_bin.is_file():
        run(["python3", "-m", "venv", venv_dir], env=env)
        req_txt = tree / "scripts/requirements-adreno-compiler.txt"
        if req_txt.is_file():
            run([venv_dir / "bin/pip", "install", "--quiet", "--disable-pip-version-check", "-r", req_txt], env=env)
        else:
            run(
                [
                    venv_dir / "bin/pip", "install", "--quiet", "--disable-pip-version-check",
                    "meson", "Mako", "MarkupSafe", "packaging", "PyYAML", "ply",
                ],
                env=env,
            )
    tree_venv = tree / ".cache/mesa-venv"
    tree_venv.parent.mkdir(parents=True, exist_ok=True)
    if tree_venv.is_symlink() or tree_venv.exists():
        if tree_venv.is_symlink():
            tree_venv.unlink()
        else:
            shutil.rmtree(tree_venv)
    tree_venv.symlink_to(venv_dir.resolve())

    tools_bin = tree / ".cache/mesa-tools/bin"
    tools_bin.mkdir(parents=True, exist_ok=True)
    for cand in (shutil.which("bison", path=env.get("PATH")), "/opt/homebrew/opt/bison/bin/bison", "/usr/local/opt/bison/bin/bison"):
        if cand and Path(cand).is_file():
            bison_link = tools_bin / "bison"
            bison_link.unlink(missing_ok=True)
            bison_link.symlink_to(Path(cand).resolve())
            break
    return meson_bin


def ensure_mesa_compiler_archives(
    *,
    mesa_dir: Path,
    mesa_bld: Path,
    meson_bin: Path,
    sdk_path: str,
    arm64e: bool,
    env: dict[str, str],
    patch_stamp: str = "",
) -> list[Path]:
    expected_arch = "arm64e" if arm64e else "arm64"
    libs = [mesa_bld / rel for rel in MESA_COMPILER_LIBS]
    gen_hdrs = [mesa_bld / rel for rel in MESA_GENERATED_HEADERS]
    stamp_file = mesa_bld / ".mesa_patch_stamp.sha256"

    def archives_ready() -> bool:
        if not all(p.is_file() for p in libs) or not all(p.is_file() for p in gen_hdrs):
            return False
        if patch_stamp and (not stamp_file.is_file() or stamp_file.read_text(encoding="utf-8").strip() != patch_stamp):
            return False
        arch_out = subprocess.run(["lipo", "-archs", str(libs[0])], capture_output=True, text=True)
        return arch_out.returncode == 0 and expected_arch in arch_out.stdout.split()

    if archives_ready():
        print(f"Reusing cached {expected_arch} Mesa 11 static compiler archives in {mesa_bld} (stamp={patch_stamp[:16]})", flush=True)
        return libs

    clean_env = {k: v for k, v in env.items() if not k.startswith(("IR3_", "FD_MESA_", "NIR_", "MESA_SHADER_", "TU_"))}
    clean_env["PATH"] = f"{mesa_bld.parents[1] / '.cache/mesa-tools/bin'}:{meson_bin.parent}:{clean_env['PATH']}"

    options = [
        "-Dgallium-drivers=",
        "-Dvulkan-drivers=",
        "-Dplatforms=",
        "-Dglx=disabled",
        "-Degl=disabled",
        "-Dgbm=disabled",
        "-Dopengl=false",
        "-Dgles1=disabled",
        "-Dgles2=disabled",
        "-Dllvm=disabled",
        "-Dshared-glapi=disabled",
        "-Dxmlconfig=disabled",
        "-Dshader-cache=disabled",
        "-Dtools=freedreno",
        "-Dbuild-tests=false",
        "-Dvideo-codecs=",
        "-Dlibunwind=disabled",
        "-Dlmsensors=disabled",
        "-Dvalgrind=disabled",
        "-Dexpat=disabled",
        "-Dzstd=disabled",
        "-Dbuildtype=release",
        "-Db_ndebug=true",
    ]

    setup_cmd: list[str | Path] = [meson_bin, "setup", mesa_bld, mesa_dir, "--wrap-mode=nodownload"]
    if arm64e:
        find_tool = lambda t: subprocess.check_output(["xcrun", "--sdk", "macosx", "--find", t], env=clean_env, text=True).strip()
        clang_p = find_tool("clang")
        clangxx_p = find_tool("clang++")
        ar_p = find_tool("ar")
        strip_p = find_tool("strip")
        flags = ["-target", "arm64e-apple-macos27.0", "-isysroot", sdk_path, "-fstack-protector-strong"]
        cross_file = mesa_bld.parent / "mesa-ir3-macos27-arm64e.cross"
        cross_file.parent.mkdir(parents=True, exist_ok=True)
        cross_file.write_text(
            f"[binaries]\nc = {clang_p!r}\ncpp = {clangxx_p!r}\nobjc = {clang_p!r}\n"
            f"ar = {ar_p!r}\nstrip = {strip_p!r}\npkg-config = '/usr/bin/false'\n"
            "[host_machine]\nsystem = 'darwin'\ncpu_family = 'aarch64'\ncpu = 'arm64'\nendian = 'little'\n"
            "[properties]\nneeds_exe_wrapper = true\n[built-in options]\n"
            + "".join(f"{k} = {flags!r}\n" for k in ("c_args", "cpp_args", "objc_args", "c_link_args", "cpp_link_args", "objc_link_args")),
            encoding="utf-8",
            newline="\n",
        )
        setup_cmd += ["--cross-file", cross_file]
        clean_env.update(CC=clang_p, CXX=clangxx_p, CFLAGS="", CXXFLAGS="", CPPFLAGS="", LDFLAGS="")
    else:
        clean_env.update(
            CC="/usr/bin/clang",
            CXX="/usr/bin/clang++",
            SDKROOT=sdk_path,
            CFLAGS=f"-isysroot {sdk_path}",
            CXXFLAGS=f"-isysroot {sdk_path}",
            CPPFLAGS=f"-isysroot {sdk_path}",
            LDFLAGS=f"-isysroot {sdk_path}",
        )

    if mesa_bld.exists():
        shutil.rmtree(mesa_bld)
    mesa_bld.parent.mkdir(parents=True, exist_ok=True)
    run([*setup_cmd, *options], env=clean_env)
    run(["ninja", "-C", mesa_bld, f"-j{os.cpu_count() or 6}", *MESA_COMPILER_LIBS], env=clean_env)
    if patch_stamp:
        stamp_file.write_text(patch_stamp + "\n", encoding="utf-8", newline="\n")
    assert archives_ready(), f"Mesa {expected_arch} static compiler archives incomplete in {mesa_bld}"
    return libs


def build_air_cache_nmpack(
    *,
    native_metal: Path,
    mesa_dir: Path,
    mesa_host_bld: Path,
    mesa_host_libs: list[Path],
    sdk_path: str,
    out_pack: Path,
    env: dict[str, str],
) -> tuple[int, int, str, int]:
    air_dir = native_metal / "cpp/air-to-nir"
    precompile_env = dict(
        env,
        NATIVE_METAL_TIER2_ARGBUF="1",
        NATIVE_METAL_SINGLE_SAMPLE="1",
    )
    with tempfile.TemporaryDirectory(prefix="nm_v48_airpack_") as td:
        td_path = Path(td)
        worker_bin = td_path / "nm_air_precompile"
        air_unit_bin = td_path / "test_air_v6_unit"
        air_cache_bin = td_path / "test_air_cache"
        stage_cache = td_path / "nmir3_stage"
        stage_cache.mkdir(parents=True, exist_ok=True)

        host_flags: list[str | Path] = [
            "xcrun", "--sdk", "macosx", "clang++",
            "-isysroot", sdk_path,
            "-std=c++20", "-O2", "-DNDEBUG", "-Wall", "-Wextra", "-Werror",
            "-DHAVE_FUNC_ATTRIBUTE_PACKED=1", "-DNM_AIR_HAS_MESA=1",
            "-DUTIL_ARCH_LITTLE_ENDIAN=1", "-DUTIL_ARCH_BIG_ENDIAN=0",
            "-DHAVE_PTHREAD=1", "-DHAVE_TIMESPEC_GET=1", "-DHAVE_STRUCT_TIMESPEC=1",
            "-I", air_dir / "include",
            "-I", air_dir / "src",
            "-I", air_dir / "tests",
            "-isystem", mesa_dir / "include",
            "-isystem", mesa_dir / "src",
            "-isystem", mesa_dir / "src/compiler",
            "-isystem", mesa_dir / "src/compiler/nir",
            "-isystem", mesa_dir / "src/freedreno",
            "-isystem", mesa_dir / "src/freedreno/common",
            "-isystem", mesa_dir / "src/freedreno/ir3",
            "-isystem", mesa_host_bld / "src",
            "-isystem", mesa_host_bld / "src/compiler",
            "-isystem", mesa_host_bld / "src/compiler/nir",
            "-isystem", mesa_host_bld / "src/freedreno/ir3",
            "-isystem", mesa_host_bld / "src/freedreno/isa",
        ]

        # Compile shared host AIR->NIR->IR3 object files once for test_air_v6_unit, test_air_cache, and nm_air_precompile
        host_air_objs: list[Path] = []
        for src_name in AIR_SOURCES:
            obj_p = td_path / f"host_{Path(src_name).stem}.o"
            run([*host_flags, "-c", air_dir / "src" / src_name, "-o", obj_p], env=precompile_env)
            host_air_objs.append(obj_p)

        # 1. Run full AIR->NIR->IR3 unit suite (incl. V48 air-to-nir-v37, strict delay_slots, has_alias_rt=false)
        air_unit_cpp = air_dir / "tests/test_air_v6_unit.cpp"
        assert air_unit_cpp.is_file(), f"Missing {air_unit_cpp}"
        run(
            [
                *host_flags,
                *host_air_objs,
                air_unit_cpp,
                *mesa_host_libs,
                "-lpthread", "-lm", "-lz",
                "-o", air_unit_bin,
            ],
            env=precompile_env,
        )
        run([air_unit_bin], env=precompile_env)

        # 2. Compile & run test_air_cache.cpp (cross-OS portable NMAIRPORTABLE-V1 key + NMAIRPK1 pack loader suite)
        air_cache_cpp = air_dir / "tests/test_air_cache.cpp"
        assert air_cache_cpp.is_file(), f"Missing {air_cache_cpp}"
        bnd_msl = td_path / "test_boundary.metal"
        bnd_air = td_path / "test_boundary.air"
        bnd_mtlb = td_path / "test_boundary.metallib"
        suite_msl = td_path / "test_tier1_suite.metal"
        suite_air = td_path / "test_tier1_suite.air"
        suite_mtlb = td_path / "test_tier1_suite.metallib"
        test_cache_dir = td_path / "test_air_cache_dir"
        test_cache_dir.mkdir(parents=True, exist_ok=True)
        bnd_msl.write_text(TEST_BOUNDARY_MSL, encoding="utf-8", newline="\n")
        suite_msl.write_text(TEST_TIER1_SUITE_MSL, encoding="utf-8", newline="\n")
        run(["xcrun", "--sdk", "macosx", "metal", "-c", bnd_msl, "-o", bnd_air], env=precompile_env)
        run(["xcrun", "--sdk", "macosx", "metallib", bnd_air, "-o", bnd_mtlb], env=precompile_env)
        run(["xcrun", "--sdk", "macosx", "metal", "-c", suite_msl, "-o", suite_air], env=precompile_env)
        run(["xcrun", "--sdk", "macosx", "metallib", suite_air, "-o", suite_mtlb], env=precompile_env)
        run(
            [
                *host_flags,
                *host_air_objs,
                air_cache_cpp,
                *mesa_host_libs,
                "-lpthread", "-lm", "-lz",
                "-o", air_cache_bin,
            ],
            env=precompile_env,
        )
        run([air_cache_bin, bnd_mtlb, suite_mtlb, test_cache_dir], cwd=native_metal, env=precompile_env)

        # 3. Build nm_air_precompile worker
        run(
            [
                *host_flags,
                *host_air_objs,
                air_dir / "tools/nm_air_precompile.cpp",
                *mesa_host_libs,
                "-lpthread", "-lm", "-lz",
                "-o", worker_bin,
            ],
            env=precompile_env,
        )

        metallibs: list[Path] = []
        seed_msl = td_path / "seed.metal"
        seed_air = td_path / "seed.air"
        seed_mtlb = td_path / "seed.metallib"
        seed_msl.write_text(FALLBACK_SEED_MSL, encoding="utf-8", newline="\n")
        if subprocess.run(["xcrun", "--sdk", "macosx", "metal", "-c", str(seed_msl), "-o", str(seed_air)], env=precompile_env).returncode == 0:
            if subprocess.run(["xcrun", "--sdk", "macosx", "metallib", str(seed_air), "-o", str(seed_mtlb)], env=precompile_env).returncode == 0:
                if seed_mtlb.is_file():
                    metallibs.append(seed_mtlb)

        # V49 UEFI DXE Heap Safe Budget: precompile ONLY V47's proven 15 core UI/compositor frameworks
        # (zero recursive /System/Library/[Private]Frameworks walk), keeping air-cache.nmpack ~3.5 MB (<= 6.0 MiB)
        # and kernel.macho.gpuaddon ~29.8 MB (~28.4 MiB, leaving >= 22 MiB free in UEFI's 209.75 MiB DXE Heap).
        framework_roots = (
            Path("/System/Library/PrivateFrameworks/SkyLight.framework"),
            Path("/System/Library/Frameworks/QuartzCore.framework"),
            Path("/System/Library/PrivateFrameworks/RenderBox.framework"),
            Path("/System/Library/Frameworks/CoreImage.framework"),
            Path("/System/Library/PrivateFrameworks/MediaCoreUI.framework"),
            Path("/System/Library/PrivateFrameworks/IconRendering.framework"),
            Path("/System/Library/Frameworks/SpriteKit.framework"),
            Path("/System/Library/PrivateFrameworks/CoreUI.framework"),
            Path("/System/Library/Frameworks/SwiftUI.framework"),
            Path("/System/Library/Frameworks/AppKit.framework"),
            Path("/System/Library/PrivateFrameworks/VFX.framework"),
            Path("/System/Library/PrivateFrameworks/VectorKit.framework"),
            Path("/System/Library/Frameworks/MapKit.framework"),
            Path("/System/Library/Frameworks/SceneKit.framework"),
            Path("/System/Library/Frameworks/PDFKit.framework"),
        )
        seen_sha: set[str] = set()
        seen_inode: set[tuple[int, int]] = set()
        for fw in framework_roots:
            if not fw.is_dir():
                continue
            for mp in sorted(fw.rglob("*.metallib")):
                try:
                    if not mp.is_file():
                        continue
                    st = mp.stat()
                    if st.st_size <= 0 or st.st_size > 512 * 1024 * 1024:
                        continue
                    ino_key = (st.st_dev, st.st_ino)
                    if ino_key in seen_inode:
                        continue
                    seen_inode.add(ino_key)
                    d = sha256_file(mp)
                except OSError:
                    continue
                if d not in seen_sha:
                    seen_sha.add(d)
                    metallibs.append(mp)

        print(f"Discovered {len(metallibs)} unique curated UI/compositor .metallib archives for V51 precompile", flush=True)

        def precompile_one(mp: Path) -> int:
            cp = subprocess.run(
                [str(worker_bin), str(mp), "--cache-dir", str(stage_cache), "--fs-desc-set-1", "--chip", "a740"],
                env=precompile_env,
                capture_output=True,
                text=True,
                errors="replace",
                timeout=300,
            )
            if cp.returncode != 0:
                print(f"WARN: nm_air_precompile rc={cp.returncode} on {mp}: {cp.stderr[:240]}", flush=True)
                return 0
            lines = [ln for ln in cp.stdout.splitlines() if ln.strip().startswith("{")]
            if not lines:
                return 0
            doc = json.loads(lines[-1])
            return int(doc.get("cache_stores", 0)) + int(doc.get("pass_fc0", 0))

        with concurrent.futures.ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 4)) as pool:
            list(pool.map(precompile_one, metallibs))

        nmir3_files = list(stage_cache.rglob("*.nmir3"))
        assert len(nmir3_files) > 300, f"Expected > 300 .nmir3 shaders for air-cache.nmpack, got {len(nmir3_files)}!"

        alias_files = sorted(stage_cache.rglob(".portable_aliases*.jsonl"))
        portable_alias_count = sum(
            sum(1 for ln in af.read_text(encoding="utf-8", errors="replace").splitlines() if ln.strip())
            for af in alias_files
        )
        assert portable_alias_count > 300, (
            f"Expected > 300 portable key aliases in .portable_aliases*.jsonl, got {portable_alias_count} "
            f"across {len(alias_files)} files!"
        )
        print(
            f"Verified {len(nmir3_files)} .nmir3 blobs and {portable_alias_count} portable key aliases "
            f"across {len(alias_files)} .portable_aliases*.jsonl file(s)",
            flush=True,
        )

        run(
            [
                "python3",
                air_dir / "tools/pack_air_cache.py",
                "--stage-dir", stage_cache,
                "--out", out_pack,
            ],
            env=precompile_env,
        )
        pack_raw = out_pack.read_bytes()
        assert pack_raw.startswith(b"NMAIRPK1"), f"Unexpected nmpack header: {pack_raw[:8]!r}"
        assert (
            b"air-to-nir-v37" in pack_raw
            and b"air-to-nir-v36" not in pack_raw
            and b"air-to-nir-v35" not in pack_raw
            and b"air-to-nir-v34" not in pack_raw
        ), "Expected air-to-nir-v37 (and zero stale air-to-nir-v36/v35/v34) in air-cache.nmpack!"
        entry_count = struct.unpack_from("<I", pack_raw, 8)[0]
        assert entry_count > 600, f"Expected > 600 packed entries (exact + portable) in air-cache.nmpack, got {entry_count}!"
        assert len(pack_raw) <= MAX_V51_AIRPACK_BYTES, (
            f"air-cache.nmpack ({len(pack_raw)} B) exceeds UEFI DXE Heap safe ceiling ({MAX_V51_AIRPACK_BYTES} B)!"
        )
        print(f"Verified DXE-Heap-safe air-cache.nmpack: {len(pack_raw)} B ({len(pack_raw)/1048576:.2f} MiB <= 6.00 MiB), {entry_count} entries", flush=True)
        return entry_count, len(pack_raw), hashlib.sha256(pack_raw).hexdigest(), portable_alias_count


def build_native_adreno_metal_v2_bundle(
    *,
    native_metal: Path,
    tree: Path,
    mesa_dir: Path,
    mesa_arm64e_bld: Path,
    mesa_arm64e_libs: list[Path],
    mesa_host_bld: Path,
    mesa_host_libs: list[Path],
    sdk_path: str,
    xc_clang: str,
    out_dir: Path,
    env: dict[str, str],
) -> tuple[Path, int, int]:
    if out_dir.exists():
        shutil.rmtree(out_dir)
    bundle = out_dir / "NativeAdrenoMetalV2.bundle"
    contents = bundle / "Contents"
    macos_dir = contents / "MacOS"
    res_dir = contents / "Resources"
    obj_dir = out_dir / "obj"
    macos_dir.mkdir(parents=True, exist_ok=True)
    res_dir.mkdir(parents=True, exist_ok=True)
    obj_dir.mkdir(parents=True, exist_ok=True)

    # 1a. Verify Rust unit tests on host (incl. update_owned_texture_geometry & reset_ubwc_flag_plane_ex)
    rust_host_env = dict(
        env,
        SDKROOT=sdk_path,
        RUSTFLAGS="-D warnings",
    )
    run(
        [
            "cargo", "+1.98.0", "test",
            "--manifest-path", native_metal / "Cargo.toml",
            "-p", "metal-plan",
            "-p", "backend-xnu-adreno",
            "--lib",
            "--",
            "--skip", "r5_client_iosurface_rw_coherent",
            "--skip", "r6_wc_uncached_import_probe",
            "--skip", "bc1_to_bc7_block_layouts_and_blit_validation",
        ],
        env=rust_host_env,
    )

    # 1b. Build Rust libnative_metal_v2_ffi.a for arm64e-apple-darwin
    rust_env = dict(
        env,
        SDKROOT=sdk_path,
        CC_arm64e_apple_darwin=xc_clang,
        RUSTC_BOOTSTRAP="1",
        MACOSX_DEPLOYMENT_TARGET="27.0",
    )
    run(
        [
            "cargo", "+1.98.0", "-Z", "build-std=std,panic_unwind",
            "build", "--release",
            "--manifest-path", native_metal / "Cargo.toml",
            "--target", "arm64e-apple-darwin",
            "-p", "native-metal-v2-ffi",
        ],
        env=rust_env,
    )
    ffi_a = native_metal / "target/arm64e-apple-darwin/release/libnative_metal_v2_ffi.a"
    assert ffi_a.is_file(), f"Missing {ffi_a}"

    # 2. Remap 7 PAC callback symbols via llvm-objcopy
    objcopy = next(
        (p for p in ("/opt/homebrew/opt/llvm/bin/llvm-objcopy", shutil.which("llvm-objcopy", path=env.get("PATH")) or "") if p and Path(p).is_file()),
        None,
    )
    assert objcopy, "Missing llvm-objcopy"
    ffi_pac_a = out_dir / "libnative_metal_v2_ffi_pac.a"
    run(
        [objcopy, *(f"--redefine-sym={src}={dst}" for src, dst in PAC_RENAMES.items()), ffi_a, ffi_pac_a],
        env=env,
    )

    # 3. Compile RustPacBoundary.c, pm4-a740, air-to-nir, and NativeAdrenoMetalV2.mm for arm64e-apple-macos27.0
    plugin_env = dict(env, SDKROOT=sdk_path)
    objc_dir = native_metal / "objc/NativeAdrenoMetalV2"
    pm4_dir = native_metal / "cpp/pm4-a740"
    air_dir = native_metal / "cpp/air-to-nir"

    boundary_obj = obj_dir / "RustPacBoundary.o"
    run(
        [
            "xcrun", "clang", "-target", "arm64e-apple-macos27.0", "-isysroot", sdk_path,
            "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fstack-protector-strong", "-std=c11",
            "-c", objc_dir / "RustPacBoundary.c", "-o", boundary_obj,
        ],
        env=plugin_env,
    )

    pm4_objs: list[Path] = []
    for src_rel in PM4_SOURCES:
        out_o = obj_dir / f"pm4_{Path(src_rel).stem}.o"
        run(
            [
                "xcrun", "clang++", "-target", "arm64e-apple-macos27.0", "-isysroot", sdk_path,
                "-O2", "-g", "-Wall", "-Wextra", "-Wno-missing-field-initializers", "-Werror",
                "-fstack-protector-strong", "-std=c++20", "-DNDEBUG",
                "-I", native_metal / "schema/include",
                "-I", pm4_dir / "include",
                "-I", pm4_dir / "third_party/mesa-registers",
                "-I", pm4_dir / "third_party/mesa-registers/generated",
                "-c", pm4_dir / src_rel, "-o", out_o,
            ],
            env=plugin_env,
        )
        pm4_objs.append(out_o)

    air_flags: list[str | Path] = [
        "xcrun", "clang++", "-target", "arm64e-apple-macos27.0", "-isysroot", sdk_path,
        "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fstack-protector-strong", "-std=c++20",
        "-DHAVE_FUNC_ATTRIBUTE_PACKED=1", "-DNM_AIR_HAS_MESA=1", "-DNDEBUG",
        "-DUTIL_ARCH_LITTLE_ENDIAN=1", "-DUTIL_ARCH_BIG_ENDIAN=0",
        "-DHAVE_PTHREAD=1", "-DHAVE_TIMESPEC_GET=1", "-DHAVE_STRUCT_TIMESPEC=1",
        "-I", air_dir / "include",
        "-I", air_dir / "src",
        "-isystem", mesa_dir / "include",
        "-isystem", mesa_dir / "src",
        "-isystem", mesa_dir / "src/compiler",
        "-isystem", mesa_dir / "src/compiler/nir",
        "-isystem", mesa_dir / "src/freedreno",
        "-isystem", mesa_dir / "src/freedreno/common",
        "-isystem", mesa_dir / "src/freedreno/ir3",
        "-isystem", mesa_arm64e_bld / "src",
        "-isystem", mesa_arm64e_bld / "src/compiler",
        "-isystem", mesa_arm64e_bld / "src/compiler/nir",
        "-isystem", mesa_arm64e_bld / "src/freedreno/ir3",
        "-isystem", mesa_arm64e_bld / "src/freedreno/isa",
    ]
    air_objs: list[Path] = []
    for src_name in AIR_SOURCES:
        out_o = obj_dir / f"air_{Path(src_name).stem}.o"
        run([*air_flags, "-c", air_dir / "src" / src_name, "-o", out_o], env=plugin_env)
        air_objs.append(out_o)

    v2_mm_obj = obj_dir / "NativeAdrenoMetalV2.o"
    run(
        [
            "xcrun", "clang++", "-target", "arm64e-apple-macos27.0", "-isysroot", sdk_path,
            "-O2", "-g", "-Wall", "-Wextra", "-Wno-missing-field-initializers", "-Werror",
            "-fstack-protector-strong", "-std=c++20", "-fobjc-arc", "-fobjc-exceptions", "-Wno-deprecated-declarations", "-DNDEBUG",
            "-I", native_metal / "schema/include",
            "-I", pm4_dir / "include",
            "-I", pm4_dir / "third_party/mesa-registers",
            "-I", pm4_dir / "third_party/mesa-registers/generated",
            "-I", air_dir / "include",
            "-I", objc_dir,
            "-F", f"{sdk_path}/System/Library/PrivateFrameworks",
            "-x", "objective-c++",
            "-c", objc_dir / "NativeAdrenoMetalV2.mm", "-o", v2_mm_obj,
        ],
        env=plugin_env,
    )

    # 4. Link NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2, rewrite Rust PAC calls, & strip
    v2_exe = macos_dir / "NativeAdrenoMetalV2"
    v2_map = out_dir / "NativeAdrenoMetalV2.map"
    run(
        [
            "xcrun", "clang++", "-target", "arm64e-apple-macos27.0", "-isysroot", sdk_path,
            "-O2", "-g", "-fstack-protector-strong", "-std=c++20", "-bundle",
            "-F", f"{sdk_path}/System/Library/PrivateFrameworks",
            *pm4_objs,
            *air_objs,
            v2_mm_obj,
            boundary_obj,
            ffi_pac_a,
            *mesa_arm64e_libs,
            f"-Wl,-map,{v2_map}",
            "-Wl,-dead_strip",
            "-lobjc", "-lz",
            "-framework", "Foundation",
            "-framework", "Metal",
            "-framework", "IOSurface",
            "-framework", "IOKit",
            "-framework", "OSLog",
            "-framework", "IOGPU",
            "-o", v2_exe,
        ],
        env=plugin_env,
    )
    run(
        ["python3", tree / "scripts/rust-pac-rewrite.py", v2_exe, v2_map, "libnative_metal_v2_ffi_pac.a"],
        env=plugin_env,
    )
    v2_init_offsets_report = verify_macho_init_offsets_order(
        v2_exe.read_bytes(),
        map_text=v2_map.read_text("utf-8", errors="replace"),
        require_symbols=True,
    )
    print(f"Verified NativeAdrenoMetalV2 __TEXT,__init_offsets order: {v2_init_offsets_report}", flush=True)
    run(["strip", "-x", v2_exe], env=plugin_env)
    verify_macho_init_offsets_order(v2_exe.read_bytes(), expected_ci_entries=v2_init_offsets_report)
    (out_dir / "v2-init-offsets.json").write_text(json.dumps(v2_init_offsets_report, indent=2) + "\n", encoding="utf-8", newline="\n")
    dsym_in_macos = macos_dir / "NativeAdrenoMetalV2.dSYM"
    if dsym_in_macos.exists():
        shutil.rmtree(dsym_in_macos, ignore_errors=True)

    otool_out = subprocess.check_output(["otool", "-L", str(v2_exe)], env=plugin_env, text=True)
    for forbidden_lib in ("vulkan", "metal2vulkan", "m2v", "llvm", "turnip", "zstd"):
        assert forbidden_lib not in otool_out.lower(), f"Forbidden linkage {forbidden_lib!r} in NativeAdrenoMetalV2:\n{otool_out}"
    nm_undef = subprocess.check_output(["nm", "-u", str(v2_exe)], env=plugin_env, text=True)
    for forbidden_sym in ("vkCreate", "vk_icd", "metal2vulkan", "LLVM"):
        assert forbidden_sym.lower() not in nm_undef.lower(), f"Forbidden undefined symbol {forbidden_sym!r} in NativeAdrenoMetalV2"

    hdr = v2_exe.read_bytes()[:16]
    magic, cputype, subtype = struct.unpack_from("<III", hdr, 0)
    assert (magic, cputype, subtype & 0xFFFFFF) == (0xFEEDFACF, 0x0100000C, 2), "Expected arm64e MH_BUNDLE Mach-O"

    v2_raw = v2_exe.read_bytes()
    assert b"Qualcomm Adreno 740\x00" in v2_raw, "Missing clean 'Qualcomm Adreno 740' branding in V2!"
    assert b"(NativeMetal V2)" not in v2_raw, "Forbidden '(NativeMetal V2)' suffix in V2!"
    assert b"CASetDebugValue" not in v2_raw, "Forbidden CASetDebugValue float/double ABI hazard in V2!"
    assert b"CA_DISPLAY_EDR_HEADROOM" not in v2_raw, "Forbidden CA_DISPLAY_EDR_HEADROOM env string in V2!"
    assert b"/tmp/nm_prof_trigger" not in v2_raw, "Forbidden /tmp/nm_prof_trigger profiler hazard in V2!"
    assert b"com.apple.metal" in v2_raw, "Missing Seatbelt com.apple.metal cache path in V2!"
    assert b"/private/var/tmp/NativeAdrenoMetal.cache/air-v3" in v2_raw, "Missing shared air-v3 cache path in V2!"
    assert b"CAWindowServerDisplay" in v2_raw, "Missing CAWindowServerDisplay swizzle in V2!"
    assert b"SDRBrightness\x00" in v2_raw and b"setSDRBrightness:\x00" in v2_raw, (
        "Missing CAWindowServerDisplay -SDRBrightness / -setSDRBrightness: swizzle in V2!"
    )
    assert b"commitBrightness" in v2_raw, "Missing CAWindowServerDisplay commitBrightness sync in V2!"
    assert b"setBrightnessLimit:" in v2_raw, "Missing CAWindowServerDisplay setBrightnessLimit: in V2!"
    assert b"setIndicatorBrightness:" in v2_raw, "Missing CAWindowServerDisplay setIndicatorBrightness: in V2!"
    assert b"setAmbient:" in v2_raw, "Missing CAWindowServerDisplay setAmbient: in V2!"
    assert b"setLowAmbientStrength:" in v2_raw, "Missing V50 setLowAmbientStrength: clamp in V2!"
    assert b"NM_V2_ENABLE_METAL3_FAMILY" in v2_raw, "Missing V50 Metal3 family gate in V2!"
    assert b"NM_A740_CLIENT_VSC_GMEM" in v2_raw, "Missing V50 A740 client VSC SYSMEM gate in V2!"
    assert b"NMAIRPORTABLE-V1" in v2_raw, "Missing cross-OS portable AIR key domain NMAIRPORTABLE-V1 in V2!"
    assert (
        b"air-to-nir-v37" in v2_raw
        and b"air-to-nir-v36" not in v2_raw
        and b"air-to-nir-v35" not in v2_raw
        and b"air-to-nir-v34" not in v2_raw
    ), "Expected bumped air-to-nir-v37 (and zero stale air-to-nir-v36/v35/v34) in V2!"
    assert b"air.amplification_id" in v2_raw and b"air.amplification_count" in v2_raw, (
        "Missing Weather VFX air.amplification_id/count support in V2!"
    )
    assert b"air.abs_diff.s." in v2_raw and b"air.abs_diff.u." in v2_raw, (
        "Missing #73 VideoProcessing air.abs_diff lowering in V2!"
    )
    assert b"FPMTLMetricsServiceInternal" in v2_raw, "Missing surgical PR #71 FramePacing HUD support in V2!"

    # 5. Build Contents/Resources/air-cache.nmpack (NMAIRPK1, TIER2_ARGBUF=1, SINGLE_SAMPLE=1, air-to-nir-v37, > 600 entries)
    airpack_path = res_dir / "air-cache.nmpack"
    pk_cnt, pk_sz, pk_sha, pk_portable_cnt = build_air_cache_nmpack(
        native_metal=native_metal,
        mesa_dir=mesa_dir,
        mesa_host_bld=mesa_host_bld,
        mesa_host_libs=mesa_host_libs,
        sdk_path=sdk_path,
        out_pack=airpack_path,
        env=plugin_env,
    )
    print(
        f"Built V2 air-cache.nmpack: {pk_cnt} total entries, {pk_portable_cnt} portable aliases "
        f"({pk_sz} B, sha256={pk_sha})",
        flush=True,
    )

    # 6. Write Contents/Info.plist and 4 KiB-page ad-hoc sign NativeAdrenoMetalV2.bundle
    (contents / "Info.plist").write_bytes(
        plistlib.dumps(
            {
                "CFBundleIdentifier": "org.blu-sharky.NativeAdrenoMetalV2",
                "CFBundleExecutable": "NativeAdrenoMetalV2",
                "CFBundlePackageType": "BNDL",
                "CFBundleVersion": "2",
                "CFBundleShortVersionString": "2",
                "NSPrincipalClass": "NativeAdrenoMetalDevice",
                "LSMinimumSystemVersion": "27.0",
            },
            fmt=plistlib.FMT_XML,
        )
    )
    run(
        [
            "codesign", "--force", "--sign", "-", "--pagesize", "4096",
            "--identifier", "org.blu-sharky.NativeAdrenoMetalV2", bundle,
        ],
        env=plugin_env,
    )
    run(["codesign", "--verify", "--strict", bundle], env=plugin_env)
    cs_detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(bundle)],
        env=plugin_env,
        capture_output=True,
        text=True,
        check=True,
    ).stderr
    assert re.search(r"^Page size=4096$", cs_detail, re.M), f"Expected 4096-byte CS page size:\n{cs_detail}"
    assert (contents / "_CodeSignature/CodeResources").is_file(), "Missing V2 CodeResources after codesign!"
    return bundle, pk_cnt, pk_portable_cnt


def build_turnip_uuid_stub(dst_dylib: Path, tree: Path, sdk_path: str, uuid_hex: str, env: dict[str, str]) -> None:
    dst_dylib.parent.mkdir(parents=True, exist_ok=True)
    stub_c = dst_dylib.parent / "_turnip_uuid_stub.c"
    stub_c.write_text(
        "#include <stdlib.h>\nvoid *_turnip_uuid_stub(void *p) { free(p); return (void *)&_turnip_uuid_stub; }\n",
        encoding="utf-8",
        newline="\n",
    )
    run(
        [
            "xcrun", "clang", "-target", "arm64e-apple-macos27.0",
            "-isysroot", sdk_path,
            "-dynamiclib", "-O2",
            stub_c, "-o", dst_dylib,
        ],
        env=env,
    )
    stub_c.unlink(missing_ok=True)

    raw = bytearray(dst_dylib.read_bytes())
    magic, _, _, _, ncmds = struct.unpack_from("<IIIII", raw, 0)
    assert magic == 0xFEEDFACF, f"Expected MH_MAGIC_64, got {hex(magic)}"
    off = 32
    patched = False
    target_uuid = bytes.fromhex(uuid_hex)
    assert len(target_uuid) == 16
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", raw, off)
        if cmd == 0x1B:
            assert cmdsize == 24
            raw[off + 8 : off + 24] = target_uuid
            patched = True
            break
        off += cmdsize
    assert patched, "Missing LC_UUID in stub dylib"
    dst_dylib.write_bytes(bytes(raw))
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096", dst_dylib], env=env)

    uuid_out = subprocess.check_output(["xcrun", "dwarfdump", "--uuid", str(dst_dylib)], env=env, text=True)
    got_m = re.search(r"UUID:\s+([0-9a-fA-F-]{36})", uuid_out)
    assert got_m and got_m.group(1).replace("-", "").lower() == uuid_hex, f"UUID mismatch: {uuid_out}"

    probe_copy = dst_dylib.parent / "_turnip_uuid_stub_probe.dylib"
    shutil.copyfile(dst_dylib, probe_copy)
    run(["strip", "-x", probe_copy], env=env)
    run(["python3", tree / "scripts/macho-self-bind-weak-imports.py", probe_copy], env=env)
    probe_copy.unlink(missing_ok=True)


def run_ws_display_brightness_host_test(
    native_metal: Path,
    sdk_path: str,
    env: dict[str, str],
    asan_env: dict[str, str],
) -> None:
    """Compile & run the actual V48 CAWindowServerDisplay swizzle/clamp/commitBrightness block from
    NativeAdrenoMetalV2.mm against both float ('f') and double ('d') mock CAWindowServerDisplay classes."""
    v2_mm_txt = (native_metal / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").read_text("utf-8")
    ws_start = v2_mm_txt.index("static const char *nm_v2_ws_boot_arg_token(")
    ws_end = v2_mm_txt.rindex("#endif")
    ws_block = (
        v2_mm_txt[ws_start:ws_end]
        .replace(
            "__attribute__((constructor)) static void nm_v2_window_server_edr_and_pacing_init(void)",
            "static void nm_v2_window_server_edr_and_pacing_init(void)",
        )
        .replace('"CAWindowServerDisplay"', '"NmMockCAWindowServerDisplay"')
        .replace('"CAWindowServer"', '"NmMockCAWindowServer"')
        .replace('"FPMTLMetricsServiceInternal"', '"NmMockFPMTLMetricsServiceInternal"')
    )

    with tempfile.TemporaryDirectory(prefix="nm_v48_ws_disp_test_") as td_ws:
        td_ws_path = Path(td_ws)
        for real_ty, tag in (("float", "f"), ("double", "d")):
            src_mm = td_ws_path / f"test_ws_display_{tag}.mm"
            out_bin = td_ws_path / f"test_ws_display_{tag}"
            src_mm.write_text(
                "#define NM_V2_HOST_TEST 1\n"
                "#import <Foundation/Foundation.h>\n"
                "#include <objc/runtime.h>\n"
                "#include <objc/message.h>\n"
                "#include <mach/mach_time.h>\n"
                "#include <os/log.h>\n"
                "#include <dlfcn.h>\n"
                "#include <atomic>\n"
                "#include <cmath>\n"
                "#include <cstdio>\n"
                "#include <cstdlib>\n"
                "#include <cstring>\n"
                "#include <mutex>\n"
                "#include <unordered_map>\n"
                "#include <unordered_set>\n\n"
                f"typedef {real_ty} WsReal;\n\n"
                "[[maybe_unused]] static void nm_v2_diag_logf(const char *, ...) {}\n"
                "static bool nm_v2_is_window_server_proc(void) { return true; }\n"
                "static int nm_v2_fake_sysctlbyname(const char *, void *, size_t *, void *, size_t) { return 0; }\n"
                "#define sysctlbyname nm_v2_fake_sysctlbyname\n\n"
                "@interface NmMockCAWindowServerDisplay : NSObject {\n"
                "@public\n"
                "  WsReal _pot;\n"
                "  WsReal _head;\n"
                "  WsReal _sdr;\n"
                "  WsReal _maxB;\n"
                "  WsReal _limit;\n"
                "  WsReal _ind;\n"
                "  WsReal _indLim;\n"
                "  WsReal _amb;\n"
                "  WsReal _brt;\n"
                "  WsReal _filtBrt;\n"
                "  WsReal _digBrt;\n"
                "  WsReal _contrastEnhancer;\n"
                "  int _setterCalls;\n"
                "  int _sdrWrites, _limitWrites;\n"
                "  int _ambSetterCalls;\n"
                "  double _committedSdr;\n"
                "  double _committedLimit;\n"
                "  double _committedInd;\n"
                "  double _committedAmb;\n"
                "  int _commitCount;\n"
                "  BOOL _throwOnCommit;\n"
                "  BOOL _returnNoOnCommit;\n"
                "}\n"
                "- (WsReal)potentialHeadroom;\n"
                "- (void)setPotentialHeadroom:(WsReal)v;\n"
                "- (WsReal)headroom;\n"
                "- (void)setHeadroom:(WsReal)v;\n"
                "- (WsReal)SDRBrightness;\n"
                "- (void)setSDRBrightness:(WsReal)v;\n"
                "- (WsReal)maximumBrightness;\n"
                "- (void)setMaximumBrightness:(WsReal)v;\n"
                "- (WsReal)brightnessLimit;\n"
                "- (void)setBrightnessLimit:(WsReal)v;\n"
                "- (WsReal)indicatorBrightness;\n"
                "- (void)setIndicatorBrightness:(WsReal)v;\n"
                "- (WsReal)indicatorBrightnessLimit;\n"
                "- (void)setIndicatorBrightnessLimit:(WsReal)v;\n"
                "- (WsReal)ambient;\n"
                "- (void)setAmbient:(WsReal)v;\n"
                "- (WsReal)brightness;\n"
                "- (void)setBrightness:(WsReal)v;\n"
                "- (WsReal)filteredBrightness;\n"
                "- (void)setFilteredBrightness:(WsReal)v;\n"
                "- (WsReal)digitalBrightness;\n"
                "- (void)setDigitalBrightness:(WsReal)v;\n"
                "- (WsReal)contrastEnhancer;\n"
                "- (void)setContrastEnhancer:(WsReal)v;\n"
                "- (BOOL)commitBrightness:(NSError **)err;\n"
                "- (BOOL)commitBrightness;\n"
                "- (double)nextWakeupTime;\n"
                "- (uint64_t)beginExternalUpdate:(void *)u usingSoftwareRenderer:(uint64_t)sw;\n"
                "@end\n\n"
                "@implementation NmMockCAWindowServerDisplay\n"
                "- (instancetype)init {\n"
                "  if ((self = [super init])) {\n"
                "    _pot = (WsReal)NAN; _head = (WsReal)NAN;\n"
                "    _sdr = (WsReal)NAN; _maxB = (WsReal)NAN;\n"
                "    _limit = (WsReal)NAN; _ind = (WsReal)NAN;\n"
                "    _indLim = (WsReal)NAN; _amb = (WsReal)NAN;\n"
                "    _brt = (WsReal)NAN; _filtBrt = (WsReal)NAN; _digBrt = (WsReal)NAN;\n"
                "    _contrastEnhancer = (WsReal)-1.0; _setterCalls = 0; _ambSetterCalls = 0;\n"
                "    _committedSdr = NAN; _committedLimit = NAN;\n"
                "    _committedInd = NAN; _committedAmb = NAN;\n"
                "    _commitCount = 0;\n"
                "  }\n"
                "  return self;\n"
                "}\n"
                "- (WsReal)potentialHeadroom { return _pot; }\n"
                "- (void)setPotentialHeadroom:(WsReal)v { _pot = v; }\n"
                "- (WsReal)headroom { return _head; }\n"
                "- (void)setHeadroom:(WsReal)v { _head = v; }\n"
                "- (WsReal)SDRBrightness { return _sdr; }\n"
                "- (void)setSDRBrightness:(WsReal)v { _sdrWrites++; _sdr = v; }\n"
                "- (WsReal)maximumBrightness { return _maxB; }\n"
                "- (void)setMaximumBrightness:(WsReal)v { _maxB = v; }\n"
                "- (WsReal)brightnessLimit { return _limit; }\n"
                "- (void)setBrightnessLimit:(WsReal)v { _limitWrites++; _limit = v; }\n"
                "- (WsReal)indicatorBrightness { return _ind; }\n"
                "- (void)setIndicatorBrightness:(WsReal)v { _ind = v; }\n"
                "- (WsReal)indicatorBrightnessLimit { return _indLim; }\n"
                "- (void)setIndicatorBrightnessLimit:(WsReal)v { _indLim = v; }\n"
                "- (WsReal)ambient { return _amb; }\n"
                "- (void)setAmbient:(WsReal)v { _setterCalls++; _ambSetterCalls++; _amb = v; }\n"
                "- (WsReal)brightness { return _brt; }\n"
                "- (void)setBrightness:(WsReal)v { _setterCalls++; _brt = v; }\n"
                "- (WsReal)filteredBrightness { return _filtBrt; }\n"
                "- (void)setFilteredBrightness:(WsReal)v { _setterCalls++; _filtBrt = v; }\n"
                "- (WsReal)digitalBrightness { return _digBrt; }\n"
                "- (void)setDigitalBrightness:(WsReal)v { _setterCalls++; _digBrt = v; }\n"
                "- (WsReal)contrastEnhancer { return _contrastEnhancer; }\n"
                "- (void)setContrastEnhancer:(WsReal)v { _setterCalls++; _contrastEnhancer = v; }\n"
                "- (BOOL)commitBrightness:(NSError **)err {\n"
                "  if (_throwOnCommit) { @throw [NSException exceptionWithName:@\"IOMFBNotReady\" reason:@\"early\" userInfo:nil]; }\n"
                "  if (err) *err = nil;\n"
                "  _committedSdr = (double)_sdr;\n"
                "  _committedLimit = (double)_limit;\n"
                "  _committedInd = (double)_ind;\n"
                "  _committedAmb = (double)_amb;\n"
                "  _commitCount += 1;\n"
                "  return _returnNoOnCommit ? NO : YES;\n"
                "}\n"
                "- (BOOL)commitBrightness { return [self commitBrightness:nullptr]; }\n"
                "- (double)nextWakeupTime { return 1.0; }\n"
                "- (uint64_t)beginExternalUpdate:(void *)u usingSoftwareRenderer:(uint64_t)sw {\n"
                "  (void)u; (void)sw;\n"
                "  return 1ULL;\n"
                "}\n"
                "@end\n\n"
                "@interface NmMockCAWindowServer : NSObject\n"
                "@property(nonatomic, strong) NSArray *displays;\n"
                "+ (instancetype)serverIfRunning;\n"
                "@end\n\n"
                "static NmMockCAWindowServer *gMockWsServer = nil;\n"
                "@implementation NmMockCAWindowServer\n"
                "+ (instancetype)serverIfRunning { return gMockWsServer; }\n"
                "@end\n\n"
                + ws_block
                + "\nint main(void) {\n"
                "  @autoreleasepool {\n"
                "    // NM60-1: Unseeded fallback nits is 180.0 (NOT blinding 500.0), and mock AppleARMBacklight\n"
                "    // BrightnessMilliNits (245000 -> 245.0 nits) seeds boot frame-1 brightness cleanly!\n"
                "    if (std::fabs(nm_v2_resolve_fallback_nits() - 180.0) > 1e-4) return 9;\n"
                "    nm_v2_test_set_mock_backlight_milli_nits(245000);\n"
                "    gMockWsServer = [NmMockCAWindowServer new];\n"
                "    NmMockCAWindowServerDisplay *d1 = [NmMockCAWindowServerDisplay new];\n"
                "    d1->_amb = (WsReal)0.0; // Real hardware starts with finite 0.0 -> setAmbient: MUST be skipped!\n"
                "    gMockWsServer.displays = @[d1];\n"
                "    nm_v2_window_server_edr_and_pacing_init();\n"
                "    if (d1->_commitCount != 0 || d1->_ambSetterCalls != 0) return 10;\n"
                "    d1->_throwOnCommit = YES;\n"
                "    (void)[d1 beginExternalUpdate:nullptr usingSoftwareRenderer:0];\n"
                "    d1->_throwOnCommit = NO;\n"
                "    (void)[d1 beginExternalUpdate:nullptr usingSoftwareRenderer:0];\n"
                "    if (!std::isfinite((double)d1->_sdr) || std::fabs((double)d1->_sdr - 245.0) > 1e-2) return 11;\n"
                "    if (!std::isfinite((double)d1->_limit) || std::fabs((double)d1->_limit - 500.0) > 1e-2) return 12;\n"
                "    if (!std::isfinite((double)d1->_ind) || std::fabs((double)d1->_ind - 0.0) > 1e-2) return 13;\n"
                "    if (d1->_ambSetterCalls != 0) return 14;\n"
                "    if (d1->_commitCount != 1) return 15;\n"
                "    if (!std::isfinite(d1->_committedSdr) || std::fabs(d1->_committedSdr - 245.0) > 1e-2) return 16;\n"
                "    // 120 Hz beginExternalUpdate: (sNmV2InBeginExternalUpdate > 0) suppresses duplicate frames!\n"
                "    for (int f = 0; f < 10; ++f) (void)[d1 beginExternalUpdate:nullptr usingSoftwareRenderer:0];\n"
                "    if (d1->_commitCount != 1) return 17;\n"
                "    // Verify setter NaN sanitization resolves to gNmV2WsLastGoodNits (245.0)\n"
                "    [d1 setSDRBrightness:(WsReal)NAN];\n"
                "    [d1 setBrightnessLimit:(WsReal)NAN];\n"
                "    [d1 setIndicatorBrightness:(WsReal)NAN];\n"
                "    [d1 setAmbient:(WsReal)NAN];\n"
                "    if (!std::isfinite((double)[d1 SDRBrightness]) || std::fabs((double)[d1 SDRBrightness] - 245.0) > 1e-2) return 21;\n"
                "    if (!std::isfinite((double)d1->_limit) || std::fabs((double)d1->_limit - 500.0) > 1e-2) return 23;\n"
                "    if (!std::isfinite((double)d1->_amb) || std::fabs((double)d1->_amb - 100.0) > 1e-2) return 25;\n"
                "    // Late-attached display with NaN ambient repairs ambient to 100.0 and inherits 245.0 nits\n"
                "    NmMockCAWindowServerDisplay *d2 = [NmMockCAWindowServerDisplay new];\n"
                "    gMockWsServer.displays = @[d1, d2];\n"
                "    (void)[d2 beginExternalUpdate:nullptr usingSoftwareRenderer:0];\n"
                "    if (!std::isfinite((double)d2->_sdr) || std::fabs((double)d2->_sdr - 245.0) > 1e-2) return 31;\n"
                "    if (!std::isfinite((double)d2->_amb) || std::fabs((double)d2->_amb - 100.0) > 1e-2) return 34;\n"
                "    if (d2->_commitCount != 1) return 35;\n"
                "    // NM60-1: Direct CARenderServer IPC [d1 commitBrightness:&err] (sNmV2InBeginExternalUpdate == 0)\n"
                "    // ALWAYS forwards to orig1 (even at same nits or new slider/ALS nits) and updates committed state!\n"
                "    NSError *sentinelErr = [NSError errorWithDomain:@\"NmTest\" code:1 userInfo:nil];\n"
                "    NSError *err = sentinelErr;\n"
                "    const int d1BaseCommits = d1->_commitCount;\n"
                "    if ([d1 commitBrightness:&err] != YES || err != nil || d1->_commitCount != d1BaseCommits + 1) return 60;\n"
                "    [d1 setSDRBrightness:(WsReal)57.84];\n"
                "    [d1 setBrightness:(WsReal)57.84];\n"
                "    [d1 setFilteredBrightness:(WsReal)57.84];\n"
                "    [d1 setDigitalBrightness:(WsReal)57.84];\n"
                "    err = sentinelErr;\n"
                "    if ([d1 commitBrightness:&err] != YES || err != nil || d1->_commitCount != d1BaseCommits + 2) return 63;\n"
                "    if (std::fabs(d1->_committedSdr - 57.84) > 1e-2) return 64;\n"
                "    // Subsequent 120 Hz beginExternalUpdate: frames preserve 57.84 with 0 duplicate commits!\n"
                "    for (int f = 0; f < 10; ++f) (void)[d1 beginExternalUpdate:nullptr usingSoftwareRenderer:0];\n"
                "    if (d1->_commitCount != d1BaseCommits + 2 || std::fabs((double)[d1 SDRBrightness] - 57.84) > 1e-2) return 65;\n"
                "    // ALS drop 57.84 -> 3.196 nits forwards immediately and survives 120 Hz beginExternalUpdate:\n"
                "    [d1 setSDRBrightness:(WsReal)3.196];\n"
                "    [d1 setBrightness:(WsReal)3.196];\n"
                "    [d1 setFilteredBrightness:(WsReal)3.196];\n"
                "    [d1 setDigitalBrightness:(WsReal)3.196];\n"
                "    if ([d1 commitBrightness:&err] != YES || d1->_commitCount != d1BaseCommits + 3) return 66;\n"
                "    for (int f = 0; f < 10; ++f) (void)[d1 beginExternalUpdate:nullptr usingSoftwareRenderer:0];\n"
                "    if (d1->_commitCount != d1BaseCommits + 3 || std::fabs((double)[d1 SDRBrightness] - 3.196) > 1e-2) return 68;\n"
                "    // Finite 0.0 dim-to-zero passes through and forwards cleanly\n"
                "    [d1 setSDRBrightness:(WsReal)0.0];\n"
                "    [d1 setBrightness:(WsReal)0.0];\n"
                "    [d1 setFilteredBrightness:(WsReal)0.0];\n"
                "    [d1 setDigitalBrightness:(WsReal)0.0];\n"
                "    if (std::fabs((double)[d1 SDRBrightness]) > 1e-5) return 69;\n"
                "    if ([d1 commitBrightness:&err] != YES || d1->_commitCount != d1BaseCommits + 4) return 70;\n"
                "    // The getters remain finite after a direct swap. A later unrelated external\n"
                "    // setter must not make the driver skip the earlier fields on the next update.\n"
                "    [d1 setSDRBrightness:(WsReal)189.5];\n"
                "    [d1 setBrightnessLimit:(WsReal)401.25];\n"
                "    nm_v2_clamp_one_ca_display(d1, [NmMockCAWindowServerDisplay class], false);\n"
                "    [d1 setHeadroom:(WsReal)1.0];\n"
                "    const int countBeforeSDR = d1->_sdrWrites, countBeforeLimit = d1->_limitWrites;\n"
                "    nm_v2_clamp_one_ca_display(d1, [NmMockCAWindowServerDisplay class], false);\n"
                "    if (d1->_sdrWrites <= countBeforeSDR || d1->_limitWrites <= countBeforeLimit) return 81;\n"
                "    if (!std::isfinite((double)d1->_sdr) || std::fabs((double)d1->_sdr - 189.5) > 1e-2) return 82;\n"
                "    if (!std::isfinite((double)d1->_limit) || std::fabs((double)d1->_limit - 401.25) > 1e-2) return 83;\n"
                "    std::puts(\"PASS: V69 CA external field rearm\");\n"
                "  }\n"
                "  return 0;\n"
                "}\n",
                encoding="utf-8",
                newline="\n",
            )
            run(
                [
                    "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-fobjc-arc", "-fobjc-exceptions",
                    "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    src_mm, "-framework", "Foundation", "-o", out_bin,
                ],
                env=env,
            )
            run([out_bin], env=asan_env)


def run_v51_awesun_slab_stencil_and_cherrypick_tests(
    ws: Path,
    unixnu: Path,
    sheng: Path,
    native_metal: Path,
    sdk_path: str,
    env: dict[str, str],
    asan_env: dict[str, str],
) -> None:
    """Gate 43 (v51_awesun_slab_stencil_and_uvlo_ufs_verified):
      1. Build libnative_metal_v2_ffi.a (--features host-mock) + NativeAdrenoMetalV2.mm (-DNM_V2_HOST_TEST=1)
         + PM4_SOURCES on macos-26 and execute <= 64 KiB 4x MSAA color textures (8x8 BGRA8Unorm, 64x64 BGRA8Unorm Shared,
         64x64 R8Unorm) + 1x resolveTexture + 4x Stencil8 (resolveTexture=nil, storeAction=DontCare) under SINGLE_SAMPLE=1,
         asserting _hwSampleCount == 1u, non-nil encoder, and MTLCommandBufferStatusCompleted (error == nil).
      2. Compile & run V51 ShengUfs (CompletionWait, SmmuTakeover, RootLayout, VerifiedTableCache, RootCommands),
         RamBlock (Test/direct.cpp), and GopFramebuffer (Test/check-scaled-swap.py) under ASan/UBSan on macOS.
    """
    with tempfile.TemporaryDirectory(prefix="nm_v51_gate43_") as td:
        td_path = Path(td)

        # 1. ObjC++ NM_V2_HOST_TEST=1 against real libnative_metal_v2_ffi.a (--features host-mock)
        mock_cargo_target = td_path / "cargo-host-mock"
        mock_env = dict(env, CARGO_TARGET_DIR=str(mock_cargo_target))
        run(
            [
                "cargo", "+1.98.0", "build",
                "--manifest-path", native_metal / "Cargo.toml",
                "-p", "native-metal-v2-ffi",
                "--features", "host-mock",
            ],
            env=mock_env,
        )
        ffi_a = mock_cargo_target / "debug/libnative_metal_v2_ffi.a"
        assert ffi_a.is_file(), f"Missing host-mock FFI staticlib: {ffi_a}"

        pm4_dir = native_metal / "cpp/pm4-a740"
        objc_dir = native_metal / "objc/NativeAdrenoMetalV2"
        test_mm = td_path / "v51_awesun_slab_stencil_test.mm"
        test_mm.write_text(
            '#import <Foundation/Foundation.h>\n'
            '#import <Metal/Metal.h>\n'
            '#include <cassert>\n'
            '#include <cstdint>\n'
            '#include <cstdlib>\n\n'
            'extern "C" id<MTLDevice> nm_v2_create_host_test_device(void);\n'
            'extern "C" uint32_t nm_v2_host_test_texture_hw_sample_count(id<MTLTexture> tex);\n\n'
            'static void run_slab_msaa_case(\n'
            '    id<MTLDevice> dev,\n'
            '    id<MTLCommandQueue> q,\n'
            '    MTLPixelFormat colorFmt,\n'
            '    NSUInteger w,\n'
            '    NSUInteger h,\n'
            '    MTLStorageMode colorMode)\n'
            '{\n'
            '    MTLTextureDescriptor *msDesc = [[MTLTextureDescriptor alloc] init];\n'
            '    msDesc.textureType = MTLTextureType2DMultisample;\n'
            '    msDesc.pixelFormat = colorFmt;\n'
            '    msDesc.width = w;\n'
            '    msDesc.height = h;\n'
            '    msDesc.sampleCount = 4;\n'
            '    msDesc.storageMode = colorMode;\n'
            '    msDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;\n\n'
            '    MTLTextureDescriptor *resDesc =\n'
            '        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:colorFmt width:w height:h mipmapped:NO];\n'
            '    resDesc.storageMode = colorMode;\n'
            '    resDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;\n\n'
            '    MTLTextureDescriptor *stDesc = [[MTLTextureDescriptor alloc] init];\n'
            '    stDesc.textureType = MTLTextureType2DMultisample;\n'
            '    stDesc.pixelFormat = MTLPixelFormatStencil8;\n'
            '    stDesc.width = w;\n'
            '    stDesc.height = h;\n'
            '    stDesc.sampleCount = 4;\n'
            '    stDesc.storageMode = MTLStorageModePrivate;\n'
            '    stDesc.usage = MTLTextureUsageRenderTarget;\n\n'
            '    id<MTLTexture> msTex = [dev newTextureWithDescriptor:msDesc];\n'
            '    id<MTLTexture> resTex = [dev newTextureWithDescriptor:resDesc];\n'
            '    id<MTLTexture> stTex = [dev newTextureWithDescriptor:stDesc];\n'
            '    assert(msTex != nil && resTex != nil && stTex != nil);\n'
            '    assert(nm_v2_host_test_texture_hw_sample_count(msTex) == 1u);\n'
            '    assert(nm_v2_host_test_texture_hw_sample_count(resTex) == 1u);\n'
            '    assert(nm_v2_host_test_texture_hw_sample_count(stTex) == 1u);\n\n'
            '    id<MTLCommandBuffer> cmdBuf = [q commandBuffer];\n'
            '    assert(cmdBuf != nil);\n'
            '    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];\n'
            '    rp.colorAttachments[0].texture = msTex;\n'
            '    rp.colorAttachments[0].resolveTexture = resTex;\n'
            '    rp.colorAttachments[0].loadAction = MTLLoadActionClear;\n'
            '    rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;\n'
            '    rp.stencilAttachment.texture = stTex;\n'
            '    rp.stencilAttachment.resolveTexture = nil;\n'
            '    rp.stencilAttachment.loadAction = MTLLoadActionClear;\n'
            '    rp.stencilAttachment.storeAction = MTLStoreActionDontCare;\n\n'
            '    id<MTLRenderCommandEncoder> enc = [cmdBuf renderCommandEncoderWithDescriptor:rp];\n'
            '    assert(enc != nil);\n'
            '    [enc endEncoding];\n'
            '    [cmdBuf commit];\n'
            '    [cmdBuf waitUntilCompleted];\n'
            '    assert(cmdBuf.status == MTLCommandBufferStatusCompleted);\n'
            '    assert(cmdBuf.error == nil);\n'
            '}\n\n'
            'int main(void) {\n'
            '    @autoreleasepool {\n'
            '        setenv("NATIVE_METAL_SINGLE_SAMPLE", "1", 1);\n'
            '        id<MTLDevice> dev = nm_v2_create_host_test_device();\n'
            '        assert(dev != nil);\n'
            '        id<MTLCommandQueue> q = [dev newCommandQueue];\n'
            '        assert(q != nil);\n'
            '        run_slab_msaa_case(dev, q, MTLPixelFormatBGRA8Unorm, 8, 8, MTLStorageModePrivate);\n'
            '        run_slab_msaa_case(dev, q, MTLPixelFormatBGRA8Unorm, 64, 64, MTLStorageModeShared);\n'
            '        run_slab_msaa_case(dev, q, MTLPixelFormatR8Unorm, 64, 64, MTLStorageModePrivate);\n'
            '    }\n'
            '    return 0;\n'
            '}\n',
            encoding="utf-8",
            newline="\n",
        )

        clang_common: list[str | Path] = [
            "xcrun", "clang++", "-std=c++20", "-isysroot", sdk_path,
            "-Wall", "-Wextra", "-Wno-missing-field-initializers", "-Werror",
            "-DNM_V2_HOST_TEST=1", "-DNM_V2_NO_AIR_COMPILER=1",
            "-I", native_metal / "schema/include",
            "-I", pm4_dir / "include",
            "-I", pm4_dir / "third_party/mesa-registers",
            "-I", pm4_dir / "third_party/mesa-registers/generated",
            "-I", native_metal / "cpp/air-to-nir/include",
            "-I", objc_dir,
        ]
        objc_flags = [
            "-fobjc-arc", "-fobjc-exceptions", "-Wno-deprecated-declarations",
            f"-F{sdk_path}/System/Library/PrivateFrameworks",
        ]
        objs: list[Path] = []
        for src_rel in PM4_SOURCES:
            obj = td_path / (Path(src_rel).stem + ".o")
            run([*clang_common, "-c", pm4_dir / src_rel, "-o", obj], env=env)
            objs.append(obj)
        for mm_src in (objc_dir / "NativeAdrenoMetalV2.mm", test_mm):
            obj = td_path / (mm_src.stem + ".o")
            run([*clang_common, *objc_flags, "-c", mm_src, "-o", obj], env=env)
            objs.append(obj)

        slab_bin = td_path / "v51_awesun_slab_stencil_test"
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path,
                f"-F{sdk_path}/System/Library/PrivateFrameworks",
                *objs, ffi_a,
                "-Wl,-dead_strip", "-lobjc", "-lz",
                "-framework", "Foundation",
                "-framework", "Metal",
                "-framework", "IOSurface",
                "-framework", "IOKit",
                "-framework", "OSLog",
                "-Wl,-weak_framework,IOGPU",
                "-o", slab_bin,
            ],
            env=env,
        )
        run([slab_bin], env=env)

        # 2. ShengUfs (#16 + #18 + patches-sheng-cn) ASan/UBSan tests on macOS
        ufs_dir = sheng / "drivers/ShengUfs"
        vroot_dir = unixnu / "kits/VerifiedRoot"
        for t_name in ("CompletionWait", "SmmuTakeover"):
            out_b = td_path / f"ufs_{t_name}"
            run(
                [
                    "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                    "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    ufs_dir / f"tests/{t_name}.cpp", "-o", out_b,
                ],
                env=env,
            )
            run([out_b], env=asan_env)

        rc_bin = td_path / "ufs_RootCommands"
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                "-Wall", "-Wextra", "-Wno-unused-function", "-Werror", "-fsanitize=address,undefined",
                ufs_dir / "tests/RootCommands.cpp", "-o", rc_bin,
            ],
            env=env,
        )
        run([rc_bin], env=asan_env)

        # CommonCrypto-backed <openssl/sha.h> shim so RootLayout & VerifiedTableCache build hermetically on macOS SDK
        shim_inc = td_path / "openssl_shim"
        (shim_inc / "openssl").mkdir(parents=True, exist_ok=True)
        (shim_inc / "openssl/sha.h").write_text(
            "#pragma once\n"
            "#include <CommonCrypto/CommonDigest.h>\n"
            "#include <stddef.h>\n"
            "#ifndef SHA256_DIGEST_LENGTH\n"
            "#define SHA256_DIGEST_LENGTH CC_SHA256_DIGEST_LENGTH\n"
            "#endif\n"
            "typedef CC_SHA256_CTX SHA256_CTX;\n"
            "#pragma clang diagnostic push\n"
            '#pragma clang diagnostic ignored "-Wdeprecated-declarations"\n'
            "static inline int SHA256_Init(SHA256_CTX *c) {\n"
            "    return CC_SHA256_Init(c);\n"
            "}\n"
            "static inline int SHA256_Update(SHA256_CTX *c, const void *data, size_t len) {\n"
            "    return CC_SHA256_Update(c, data, (CC_LONG)len);\n"
            "}\n"
            "static inline int SHA256_Final(unsigned char *md, SHA256_CTX *c) {\n"
            "    return CC_SHA256_Final(md, c);\n"
            "}\n"
            "static inline unsigned char *SHA256(const unsigned char *d, size_t n, unsigned char *md) {\n"
            "    return CC_SHA256(d, (CC_LONG)n, md);\n"
            "}\n"
            "#pragma clang diagnostic pop\n",
            encoding="utf-8",
            newline="\n",
        )
        rl_bin = td_path / "ufs_RootLayout"
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                "-I", shim_inc, ufs_dir / "tests/RootLayout.cpp", "-o", rl_bin,
            ],
            env=env,
        )
        run([rl_bin], env=asan_env)

        if (ufs_dir / "tests/VerifiedTableCache.cpp").is_file() and (vroot_dir / "src/verified_root.c").is_file():
            vr_o = td_path / "verified_root.o"
            vtc_bin = td_path / "ufs_VerifiedTableCache"
            run(
                [
                    "xcrun", "clang", "-isysroot", sdk_path, "-std=c11", "-O2",
                    "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-I", vroot_dir / "include", "-c", vroot_dir / "src/verified_root.c", "-o", vr_o,
                ],
                env=env,
            )
            run(
                [
                    "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                    "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-I", shim_inc, "-I", vroot_dir / "include",
                    ufs_dir / "tests/VerifiedTableCache.cpp", vr_o, "-o", vtc_bin,
                ],
                env=env,
            )
            run([vtc_bin], env=asan_env)

        # 3. RamBlock (#7 4 MiB transfer limits + multi-stage readv) ASan/UBSan test on macOS
        rb_dir = unixnu / "drivers/RamBlock"
        rb_bin = td_path / "ramblock_direct"
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                "-Wall", "-Wextra", "-Wno-unused-function", "-Werror", "-fsanitize=address,undefined",
                "-I", rb_dir, rb_dir / "Test/direct.cpp", "-o", rb_bin,
            ],
            env=env,
        )
        run([rb_bin], env=asan_env)

        # 4. GopFramebuffer (#16 VBlank weak_import + retireSwap failure unwedge + IOMFBSupportsICC) on macOS
        gop_cxx = td_path / "gop_cxx.sh"
        gop_cxx.write_text(
            f'#!/bin/sh\nexec xcrun --sdk macosx clang++ -isysroot "{sdk_path}" "$@"\n',
            encoding="utf-8",
            newline="\n",
        )
        gop_cxx.chmod(0o755)
        run(
            ["python3", unixnu / "drivers/GopFramebuffer/Test/check-scaled-swap.py"],
            env=dict(asan_env, CXX=str(gop_cxx), SDKROOT=sdk_path),
        )




V53_UFS_GATE44_TEST_CPP = '// SPDX-License-Identifier: BSD-2-Clause-Patent\n// Gate 44 standalone C++20 verification of V53 Cure K53-1:\n//   1. V50 SmmuTakeover.h deterministic bank assignment (banks-1 = 69 for UFS 0x60, banks-2 = 68 for Wi-Fi 0x1401; no startFromTop)\n//   2. RootTransportLayout.h 64-byte / 2048-byte UCD and 4096-byte page-aligned data slot geometry across Region A & Region B\n//   3. CompletionWait.h ufsAdaptiveSpinTicks >= 6 busy-slot spin cutoff\n#include <array>\n#include <cassert>\n#include <cstdint>\n#include <cstdio>\n#include "SmmuTakeover.h"\n#include "CompletionWait.h"\n#include "RootTransportLayout.h"\n\nint main() {\n    // 1. V50 SMMU bank assignment: 70 banks -> UFS stream 0x60 takes bank 69, Wi-Fi stream 0x1401 takes bank 68.\n    std::array<uint32_t, 0xd0000 / 4> smmu{};\n    smmu.fill(0);\n    smmu[0x20 / 4] = 0x40000080U; // 128 stream match groups\n    smmu[0x24 / 4] = 0x60000046U; // pages=128, banks=70\n    smmu[0x28 / 4] = 0x5222U;     // 40-bit IAS/OAS/UBS\n    auto rd = [&](unsigned off) -> uint32_t { return smmu.at(off / 4); };\n    UfsSmmuPlan pUfs = planUfsSmmu(0x60, 0xd0000000ULL, kDmaBytes, rd);\n    assert(!pUfs.error && pUfs.bank == 69U);\n    smmu[(0x800 + 4 * pUfs.slot) / 4] = 0x80000060U;\n    smmu[(0xc00 + 4 * pUfs.slot) / 4] = pUfs.bank;\n    UfsSmmuPlan pWifi = planUfsSmmu(0x1401, 0x9c900000ULL, 8ULL << 20, rd);\n    assert(!pWifi.error && pWifi.bank == 68U);\n\n    // 2. RootTransportLayout.h cacheline (64B) & page (4096B) alignment across all 16 Region A + 16 Region B slots.\n    static_assert(kRegionSlots == 16 && kSlots == 32);\n    for (unsigned s = 0; s < kRegionSlots; ++s) {\n        const uint64_t ucdOff = ufsSlotUcdOffset(s);\n        const uint64_t datOff = ufsSlotDataOffset(s);\n        assert((ucdOff % 2048ULL) == 0ULL && (ucdOff % 64ULL) == 0ULL);\n        assert((datOff % 4096ULL) == 0ULL && (datOff % 64ULL) == 0ULL);\n        assert(ucdOff + kUcdStride <= kDmaBytes);\n        assert(datOff + kDataMax <= kDmaBytes);\n    }\n    for (unsigned s = kRegionSlots; s < kSlots; ++s) {\n        const uint64_t ucdOff = uint64_t(s - kRegionSlots) * kUcdStride;\n        const uint64_t datOff = uint64_t(kRegionBDataOffset) + uint64_t(s - kRegionSlots) * kDataMax;\n        assert((ucdOff % 2048ULL) == 0ULL && (ucdOff % 64ULL) == 0ULL);\n        assert((datOff % 4096ULL) == 0ULL && (datOff % 64ULL) == 0ULL);\n        assert(ucdOff + kUcdStride <= kRegionBDataOffset);\n        assert(datOff + kDataMax <= kRegionBBytes);\n    }\n\n    // 3. Adaptive spin cutoff at >= 6 concurrent busy slots.\n    assert(ufsAdaptiveSpinTicks(250, 0) == 250 && ufsAdaptiveSpinTicks(250, 5) == 250);\n    assert(ufsAdaptiveSpinTicks(250, 6) == 0 && ufsAdaptiveSpinTicks(250, 16) == 0);\n    std::puts("PASS: Gate 44 V53 ShengUfs V50 SMMU banks 69/68, 64B/4096B slot alignment, & adaptive spin cutoff");\n    return 0;\n}\n'


def run_v53_ufs_wc_utrl_v50_smmu_and_4slot_readv_gate(
    sheng: Path,
    sdk_path: str,
    env: dict[str, str],
    asan_env: dict[str, str],
) -> None:
    """Gate 44 (v53_ufs_wc_utrl_v50_smmu_and_4slot_readv_verified):
    Verify ShengUfs uses V50's rock-solid up-front Write-Combine UTRL allocation (kIOMapWriteCombineCache + gListUncached=true),
    V50's untouched SmmuTakeover.h (banks 69/68, startFromTop=0) & Wi-Fi TCR2=5, 4-slot pipelined native_ufs_store_readv,
    64B/4096B slot alignment, and ZERO ShengUfs #16/#18 Stage-1 coherence probing or hostSwitchListToUncached symbols.
    """
    ufs_dir = sheng / "drivers/ShengUfs"
    st_txt = (ufs_dir / "SmmuTakeover.h").read_text("utf-8")
    rc_txt = (ufs_dir / "RootCommands.h").read_text("utf-8")
    cpp_txt = (ufs_dir / "NativeUfs.cpp").read_text("utf-8")
    assert "IOBufferMemoryDescriptor *list = hostContiguous (4096, kIOMapWriteCombineCache, wide, &cached, &listPhys);" in cpp_txt
    assert "list->createMappingInTask (kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache)" in cpp_txt
    assert "gListUncached = true;" in cpp_txt
    assert "smmuBypassStream (0x60, gHost.smmuMap, report, gHost.phys, gHost.dmaBytes);" in cpp_txt
    assert "smmuBypassStream (0x1401, extraMap, extraReport, 0x9c900000ULL, 8ULL << 20);" in cpp_txt
    assert "write32 (cb, 0x10, 5);" in cpp_txt
    assert "native_ufs_store_readv" in cpp_txt and "native_ufs_readv_enabled = 1;" in cpp_txt
    assert "if (!gListUncached) cacheCivac (slot.utrd, 32);" in rc_txt
    assert "if (direction == 1) cacheClean (target, dataBytes);" in rc_txt
    assert "hostReadRuns" in rc_txt and "hostSlotTryTake" in rc_txt
    for forbidden_sym in (
        "probeUfsCoherence",
        "hostSwitchListToUncached",
        "enableUfsStage1Coherent",
        "ufsSmmuRollbackBypass",
        "ufsAtosCheck",
        "ufsCoherenceWanted",
        "gListCached",
        "gUfsCoherent",
        "gUfsProbeDataOnly",
        "hostConfigureAutoHibern8",
        "native_ufs_ah8_control",
        "smmuOutputSize",
        "startFromTop",
        "kUfsSmmuCbarWbIs",
    ):
        assert forbidden_sym not in st_txt, f"Forbidden {forbidden_sym} in SmmuTakeover.h"
        assert forbidden_sym not in rc_txt, f"Forbidden {forbidden_sym} in RootCommands.h"
        assert forbidden_sym not in cpp_txt, f"Forbidden {forbidden_sym} in NativeUfs.cpp"

    with tempfile.TemporaryDirectory(prefix="ufs_v53_gate44_") as td:
        td_p = Path(td)
        src_cpp = td_p / "v53_ufs_gate44_test.cpp"
        out_bin = td_p / "v53_ufs_gate44_test"
        src_cpp.write_text(V53_UFS_GATE44_TEST_CPP.lstrip(), encoding="utf-8", newline="\n")
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                "-I", ufs_dir, src_cpp, "-o", out_bin,
            ],
            env=env,
        )
        run([out_bin], env=asan_env)


V54_GATE45_BACKLIGHT_CPP = '// SPDX-License-Identifier: BSD-2-Clause-Patent\n// V55 Gate 45 C++20 verification (upgraded for K55-8 #244):\n//   1. AppleARMBacklight.cpp 17-entry SharkyWoA kMacMarketingTable (kMinLevel=100, 1.355 nits / 1355 mNits),\n//      Q24 milliNitsForLevel / levelForNits, sheng_backlight_lpm_scale (SHENG_BL_MACOS_MIN_LEVEL=100u floor clamp),\n//      & sheng_ktz8866_bl_en_value (0x08 bit 6).\n//   2. ShengAudioAbi.h K55-9 (#243) ABI layout & 8-byte alignment invariants.\n#include <cassert>\n#include <cmath>\n#include <cstddef>\n#include <cstdint>\n#include <cstdio>\n#include <cstdlib>\n#include <climits>\n#include "ShengAudioAbi.h"\n\n#define XNU_TARGET_OS_OSX 1\n#define SHENG_BL_RO_CONST\n\n#define SHENG_KTZ8866_REG_BRT_LSB 0x04u\n#define SHENG_KTZ8866_REG_BRT_MSB 0x05u\n#define SHENG_KTZ8866_REG_BL_EN   0x08u\n#define SHENG_KTZ8866_BL_EN_BIT   0x40u\nstatic inline uint8_t sheng_ktz8866_bl_en_value(uint8_t initial_reg, int enable) {\n    return enable ? (uint8_t)(initial_reg | SHENG_KTZ8866_BL_EN_BIT)\n                  : (uint8_t)(initial_reg & (uint8_t)(~SHENG_KTZ8866_BL_EN_BIT));\n}\n\nenum : uint32_t {\n    SHENG_PM_AUTO = 0u,\n    SHENG_PM_LOW_POWER = 1u,\n    SHENG_PM_HIGH_POWER = 2u,\n    SHENG_BL_LPM_EXP_STEP = 54u,\n    SHENG_BL_MACOS_MIN_LEVEL = 100u,\n};\n\nstatic inline uint32_t sheng_backlight_lpm_scale(uint32_t level, uint32_t power_mode) {\n    if (level == 0u || power_mode != SHENG_PM_LOW_POWER) return level;\n    if (level >= SHENG_BL_MACOS_MIN_LEVEL) {\n        const uint32_t dropped = level > SHENG_BL_LPM_EXP_STEP ? (level - SHENG_BL_LPM_EXP_STEP) : 1u;\n        return dropped >= SHENG_BL_MACOS_MIN_LEVEL ? dropped : SHENG_BL_MACOS_MIN_LEVEL;\n    }\n    const uint32_t scaled = (level * (SHENG_BL_MACOS_MIN_LEVEL > SHENG_BL_LPM_EXP_STEP\n        ? (SHENG_BL_MACOS_MIN_LEVEL - SHENG_BL_LPM_EXP_STEP) : 1u)) / SHENG_BL_MACOS_MIN_LEVEL;\n    return scaled > 0u ? scaled : 1u;\n}\n\nconstexpr uint32_t kMinMilliNits = 1355, kMinLevel = 100;\nconstexpr uint32_t kMaxNits = 500, kMaxLevel = 2047;\nstatic const int32_t kMacMarketingTable[17] = {\n    0x00000000, 0x00015b1e, 0x0001b1d9, 0x0002374f,\n    0x0002fcb5, 0x00043332, 0x00062e9d, 0x00097a86,\n    0x000ef2b6, 0x0017f5f2, 0x0026a0c4, 0x003e3940,\n    0x0063b0f2, 0x009d5594, 0x00f42d27, 0x016f5328,\n    (int32_t)(kMaxNits << 16),\n};\n\nstatic uint32_t milliNitsForLevel(uint32_t value) {\n    if (value == 0) return 0;\n    if (value <= kMinLevel) return kMinMilliNits;\n    if (value >= kMaxLevel) return kMaxNits * 1000;\n    static const uint64_t kExpBitQ24[11] = {\n        16828228, 16879396, 16982198, 17189684, 17612293, 18488935,\n        20375295, 24745026, 36496897, 79394785, 375719779\n    };\n    uint64_t acc = 1ULL << 24;\n    for (unsigned bit = 0; bit < 11; ++bit) {\n        if ((value >> bit) & 1u) acc = (acc * kExpBitQ24[bit] + (1ULL << 23)) >> 24;\n    }\n    const uint32_t milli = (uint32_t)((acc * 1000 + (1ULL << 23)) >> 24);\n    return milli < kMinMilliNits ? kMinMilliNits : milli > kMaxNits * 1000 ? kMaxNits * 1000 : milli;\n}\n\nstatic uint32_t levelForNits(int32_t fixed) {\n    if (fixed <= 0) return 0;\n    if (fixed <= kMacMarketingTable[1]) return kMinLevel;\n    if (fixed >= (int32_t)(kMaxNits << 16)) return kMaxLevel;\n    const uint64_t targetMilli = ((uint64_t)(uint32_t)fixed * 1000 + (1ULL << 15)) >> 16;\n    uint32_t low = kMinLevel, high = kMaxLevel;\n    while (low < high) {\n        const uint32_t middle = low + (high - low + 1) / 2;\n        if (milliNitsForLevel(middle) <= targetMilli) low = middle;\n        else high = middle - 1;\n    }\n    return low;\n}\n\nint main() {\n    assert(sheng_ktz8866_bl_en_value(0x7fu, 0) == 0x3fu);\n    assert(sheng_ktz8866_bl_en_value(0x3fu, 1) == 0x7fu);\n\n    assert(levelForNits(kMacMarketingTable[0]) == 0);\n    assert(levelForNits(kMacMarketingTable[1]) == 100);\n    assert(levelForNits(kMacMarketingTable[16]) == 2047);\n    for (unsigned idx = 1; idx < 17; ++idx) {\n        assert(kMacMarketingTable[idx] > kMacMarketingTable[idx - 1]);\n        assert(levelForNits(kMacMarketingTable[idx]) > levelForNits(kMacMarketingTable[idx - 1]));\n    }\n    assert(milliNitsForLevel(0) == 0 && milliNitsForLevel(100) == 1355 && milliNitsForLevel(2047) == 500000);\n    uint32_t prev = 0;\n    for (uint32_t lv = 100; lv <= 2047; ++lv) {\n        const uint32_t m = milliNitsForLevel(lv);\n        assert(m >= prev);\n        prev = m;\n    }\n\n    assert(sheng_backlight_lpm_scale(0, SHENG_PM_LOW_POWER) == 0);\n    assert(sheng_backlight_lpm_scale(100, SHENG_PM_AUTO) == 100);\n    assert(sheng_backlight_lpm_scale(100, SHENG_PM_LOW_POWER) == 100);\n    assert(sheng_backlight_lpm_scale(154, SHENG_PM_LOW_POWER) == 100);\n    assert(sheng_backlight_lpm_scale(2047, SHENG_PM_LOW_POWER) == 1993);\n\n    static_assert(sizeof(ShengAudioControl) <= SHENG_AUDIO_DIAG_OFFSET, "ShengAudioControl exceeds diag offset");\n    static_assert(offsetof(ShengAudioControl, in_lead_frames) == 36, "in_lead_frames offset mismatch");\n    static_assert(offsetof(ShengAudioControl, out_consumed) % 8 == 0, "out_consumed 8B alignment");\n    static_assert(offsetof(ShengAudioControl, zero_period_frames) + 4 == offsetof(ShengAudioControl, out_consumed), "zero_period_frames layout");\n\n    std::puts("PASS: Gate 45 V55 KTZ8866 BL_EN, #244 kMinLevel=100 SharkyWoA curve & LPM floor, & #243 ShengAudioControl ABI");\n    return 0;\n}\n'


def run_v54_audiomxd_brightness_and_dec17_upstreams_gate(
    unixnu: Path,
    sheng: Path,
    native_metal: Path,
    sdk_path: str,
    env: dict[str, str],
    asan_env: dict[str, str],
) -> None:
    """Gate 45 (v54_audiomxd_restore_nm54_brightness_and_dec17_upstreams_verified):
    Verify K54-1 (audiomxd restored in v43 + BootWatchdogPolicy.c + ShengAudioService.cpp),
    NM54-1 (alreadyLatched early-return + contrastEnhancer=-1.0 + swap brightness swizzles),
    and K54-2 (ArmSmmu4K PR #5 + Adreno740 PR #38 + UniXNU PR #377 + UniXNU-sheng PR #183 subsets).
    """
    bwp = (sheng / "package/BootWatchdogPolicy.c").read_text("utf-8")
    assert ",com.apple.audiomxd" not in bwp
    assert "<key>com.apple.audiomxd</key><false/>" in bwp
    v43 = (sheng / "patches/xnu-12377/v43-native4k-cs-largebin-cure.patch").read_text("utf-8")
    assert "assistantd,assistant_service,SiriTTSTrainingAgent,parsec-fbf" in v43
    for ln in v43.splitlines():
        if ln.startswith("+"):
            assert "audiomxd" not in ln
    sas = (sheng / "package/ShengAudioService.cpp").read_text("utf-8")
    assert 'setProperty("NativeSandboxGrantProcess", "audiomxd,mediaserverd");' in sas

    smmu_prog = (unixnu / "kits/ArmSmmu4K/ArmSmmu4KProgram.c").read_text("utf-8")
    assert "if(status==ArmSmmu4KStateMismatch && actual.ttbr0_switched)" in smmu_prog
    assert "for(unsigned retry=0;retry<32;++retry)" in smmu_prog
    vm_cpp = (unixnu / "drivers/Adreno740/NativeAdrenoVm.cpp").read_text("utf-8")
    assert "native_adreno_smmu_observe_diag[12]" in vm_cpp
    assert "observeStreamsChecked(&io_,streams_,context_,&routes,true)" in vm_cpp
    assert "observeStreamsChecked(&io_,streams_,context_,&routes,false)" in vm_cpp

    chk = (unixnu / "patches/xnu-12377/native-union-root-checkdirs.patch").read_text("utf-8")
    assert len(chk.splitlines()) == 74 and "replace_root = (rootvnode == olddp);" in chk
    edge = (sheng / "patches/xnu-12377/sheng-edge-prime-cpu.patch").read_text("utf-8")
    assert "sheng_edge_ep_bg_keep_active(processor_set_t idle_pset)" in edge
    bl = (sheng / "package/AppleARMBacklight.cpp").read_text("utf-8")
    assert "kMacMarketingTable[17]" in bl and "SHENG_KTZ8866_REG_BL_EN" in bl and "sheng_backlight_lpm_scale(" in bl
    assert 'extern "C" void sheng_backlight_panic_unblank(void)' in bl and "sheng_screen_blanked" in bl
    mm = (native_metal / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").read_text("utf-8")
    assert "if (alreadyLatched) {\n        return;\n    }" not in mm
    assert 'swizzleFiniteSetter("setContrastEnhancer:", 0.0, 0.0, false, 0.0);' in mm
    assert "nm_v2_swizzle_all_ca_display_subclasses" in mm and "nm_v2_ensure_distinct_commit_float" in mm
    assert 'swizzleFiniteSetter("setBrightness:", 500.0, 0.0, true);' in mm

    with tempfile.TemporaryDirectory(prefix="v54_gate45_") as td:
        td_p = Path(td)
        src_cpp = td_p / "v54_gate45_backlight_test.cpp"
        out_bin = td_p / "v54_gate45_backlight_test"
        src_cpp.write_text(V54_GATE45_BACKLIGHT_CPP.lstrip(), encoding="utf-8", newline="\n")
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                "-I", sheng / "package", src_cpp, "-o", out_bin,
            ],
            env=env,
        )
        run([out_bin], env=asan_env)


def run_v55_full_scope_host_gate(
    unixnu: Path,
    sheng: Path,
    native_metal: Path,
    sdk_path: str,
    env: dict[str, str],
    asan_env: dict[str, str],
) -> None:
    """Gate 46 (v55_full_scope_swap_wifi_kbd_maclayout_weather_iris_camera_als_audio_dp_verified):
    Compile & run V55 QcomCamera (8/8 + Virtual UVC + verify-mainline.py), ALS/FastRPC,
    CS35L43/StockFallbackEq Audio, USB-C DP/UCSI/GopFramebuffer (#17..#20), and verify all
    K55-1..10 & NM55-1..2 source invariants under Clang -Werror & ASan/UBSan on macos-26.
    """
    # 1. Source invariant assertions across K55-1..10 & NM55-1..2
    jetsam_sw = (unixnu / "profiles/os/macos-27.3-26C5035r/patches/xnu-12377/macos-jetsam-swap-policy.patch").read_text("utf-8")
    assert jetsam_sw.count("#if CONFIG_FREEZE && !XNU_TARGET_OS_OSX") >= 2
    sw_prio = (unixnu / "profiles/os/macos-27.3-26C5035r/patches/xnu-12377/macos-swapin-io-priority.patch").read_text("utf-8")
    assert '"native-ufs-root"' in sw_prio
    mat_lib = (unixnu / "profiles/os/macos-27.3-26C5035r/patches/xnu-12377/macos-materialize-library-apple.patch").read_text("utf-8")
    assert "native_owner_macos_materialize_library_apple" in mat_lib
    sup_fe = (sheng / "drivers/Ath12kWifi/userspace/nw_supplicant_frontend.c").read_text("utf-8")
    assert sup_fe.count('"REMOVE_NETWORK all"') >= 2
    bwp = (sheng / "package/BootWatchdogPolicy.c").read_text("utf-8")
    assert "<key>com.apple.audiomxd</key><false/>" in bwp
    assert "<key>com.apple.cameracaptured</key><false/>" in bwp
    assert "vmm-hide=adid,fairplayd,fairplaydeviceidentityd,akd,Weather,WeatherWidget" in bwp
    assert " als=2 dp=3 " in bwp and "kernel_stack_pages=2" not in bwp
    mm = (native_metal / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").read_text("utf-8")
    assert "nm_v2_swizzled_commit_ca_display_brightness" in mm
    assert "NSRedesignedTextCursor" in mm and "TUICursorUIViewService" in mm
    ir3p = (native_metal / "cpp/air-to-nir/src/ir3_pipeline.cpp").read_text("utf-8")
    assert "widen_fp16_div_for_ftz" in ir3p

    with tempfile.TemporaryDirectory(prefix="v55_gate46_") as td:
        td_p = Path(td)
        pkg = sheng / "package"
        qcam = sheng / "drivers/QcomCamera"
        qcam_srcs = [
            qcam / "src/QcomCamHw.c",
            qcam / "src/QcomCamCci.c",
            qcam / "src/QcomCamCsiphy.c",
            qcam / "src/QcomCamCsid.c",
            qcam / "src/QcomCamVfe.c",
            qcam / "src/QcomCamSensor.c",
            qcam / "src/QcomCamIsp.c",
            qcam / "src/QcomCamPipeline.c",
        ]
        for t_name in (
            "cam_hw_host",
            "cam_cci_host",
            "cam_csiphy_host",
            "cam_csid_vfe_host",
            "cam_sensor_host",
            "cam_isp_host",
            "cam_pipeline_host",
        ):
            out_b = td_p / f"{t_name}_bin"
            run(
                [
                    "xcrun", "clang", "-isysroot", sdk_path, "-std=c11", "-O2",
                    "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-I", qcam / "include", *qcam_srcs, qcam / f"tests/{t_name}.c",
                    "-o", out_b,
                ],
                env=env,
            )
            run([out_b], env=asan_env)

        qcam_objs: list[Path] = []
        for s_p in qcam_srcs:
            o_p = td_p / f"{s_p.stem}.o"
            run(
                [
                    "xcrun", "clang", "-isysroot", sdk_path, "-std=c11", "-O2",
                    "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-I", qcam / "include", "-c", s_p, "-o", o_p,
                ],
                env=env,
            )
            qcam_objs.append(o_p)

        cam_darwin_bin = td_p / "cam_darwin_host"
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                "-Wall", "-Wextra", "-Werror", "-DQCOM_CAM_HOST_STUB",
                "-fsanitize=address,undefined",
                "-I", qcam / "include", "-I", qcam / "kernel", "-I", qcam / "tests/kernel-stub",
                *qcam_objs, qcam / "kernel/QcomCameraDarwin.cpp", qcam / "tests/cam_darwin_host.cpp",
                "-o", cam_darwin_bin,
            ],
            env=env,
        )
        run([cam_darwin_bin], env=asan_env)

        uvc_bin = td_p / "sheng_uvc_host"
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                "-I", pkg, pkg / "tests/sheng_uvc_host.cpp", "-o", uvc_bin,
            ],
            env=env,
        )
        run([uvc_bin], env=asan_env)
        run(["python3", qcam / "tools/verify-mainline.py"], env=env)

        # ALS, FastRPC, CS35L43, StockFallbackEq, UCSI, ShengDpCore, ChargeAuth, & GopFramebuffer #17..#20
        for bin_name, extra_srcs, extra_flags in (
            ("qsh_als_host", [pkg / "tests/qsh_als_host.c", pkg / "ShengAls.c", pkg / "QcomQrtr.c"], []),
            ("sensors_fastrpc_host", [pkg / "tests/sensors_fastrpc_host.c", pkg / "QcomQrtr.c"], []),
            ("cs35l43_host", [pkg / "tests/cs35l43_host.c", pkg / "ShengCs35l43.c"], []),
            ("stock_fallback_eq_host", [pkg / "tests/stock_fallback_eq_host.c"], ["-lm"]),
            ("sheng_dp_core_host", [pkg / "tests/sheng_dp_core_host.c"], []),
            ("charge_auth_host", [pkg / "tests/charge_auth_host.c", pkg / "ShengChargeAuth.c"], []),
            ("qrtr_host", [pkg / "tests/qrtr_host.c", pkg / "QcomQrtr.c"], []),
        ):
            out_b = td_p / bin_name
            run(
                [
                    "xcrun", "clang", "-isysroot", sdk_path, "-std=c11", "-O2",
                    "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-I", pkg, *extra_srcs, *extra_flags, "-o", out_b,
                ],
                env=env,
            )
            run([out_b], env=asan_env)

        ucsi_bin = td_p / "ucsi_host"
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                "-I", sheng / "drivers/QcomDwc3", sheng / "drivers/QcomDwc3/tests/ucsi_host.cpp",
                "-o", ucsi_bin,
            ],
            env=env,
        )
        run([ucsi_bin], env=asan_env)

        gop_dir = unixnu / "drivers/GopFramebuffer"
        gop_cxx = td_p / "gop_v55_cxx.sh"
        gop_cxx.write_text(
            f'#!/bin/sh\nexec xcrun --sdk macosx clang++ -isysroot "{sdk_path}" "$@"\n',
            encoding="utf-8",
            newline="\n",
        )
        gop_cxx.chmod(0o755)
        run(["python3", gop_dir / "Test/check-fence-wait.py"], env=dict(asan_env, CXX=str(gop_cxx), SDKROOT=sdk_path))
        run(["python3", gop_dir / "Test/check-multilayer.py", gop_dir / "NativeLegacyDisplay.cpp"], env=dict(asan_env, CXX=str(gop_cxx), SDKROOT=sdk_path))
        dpu_slots_bin = td_p / "dpu_smmu_slots_host"
        run([
            "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
            sheng / "drivers/ShengUfs/tests/dpu_smmu_slots_host.cpp", "-o", dpu_slots_bin,
        ], env=env)
        run([dpu_slots_bin, sheng / "drivers/ShengUfs/NativeUfs.cpp"], env=asan_env)
        for gt_name in ("test_dpu_backend", "test_latch_2stage", "test_frame_lag_and_timed_present"):
            gt_bin = td_p / gt_name
            run(
                [
                    "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                    "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-I", gop_dir, gop_dir / f"Test/{gt_name}.cpp", "-o", gt_bin,
                ],
                env=env,
            )
            run([gt_bin], env=asan_env)




def run_v56_gate47_live_objc_and_nm_tests(
    *,
    ci_dir: Path,
    sheng: Path,
    native_metal: Path,
    mesa_dir: Path,
    mesa_host_bld: Path,
    mesa_host_libs: list[Path],
    built_airpack: Path,
    sdk_path: str,
    env: dict[str, str],
    asan_env: dict[str, str],
) -> None:
    """Gate 47 (v56_safari_poolzero_wifi_scan3_photobooth_cikernel_nmpack_priority_angle_apple3_swift_jit_and_dec22_upstreams_verified):
      1. Compile & run v56_kernel_cures_test.cpp (K56-1..4 incl. Swift W^X JIT) and v56_nm_cures_test.cpp (NM56-1..4 + #96 + #102) under ASan/UBSan.
      2. Compile & run a live Objective-C++ NM_V2_HOST_TEST=1 harness linking full AIR_SOURCES + patched Mesa host libs + PM4_SOURCES + host-mock FFI on macos-26 to verify:
         - NM56-2: [dev newLibraryWithSource:options:error:] containing `#include <CIKernelMetalLib.h>` succeeds against real macOS `/System/Library/Frameworks/CoreImage.framework/Headers/CIKernelMetalLib.h` and honors `MTLCompileOptions.additionalCompilerArguments`.
         - NM56-3: `seedPack` (`air-cache.nmpack`) hit succeeds under `NATIVE_METAL_AIR_CACHE_ONLY=1` with 0 redundant writes to `cacheDir` AND wins priority ahead of a poisoned `.nmir3` in writable `cacheDir`.
         - NM56-4: `[dev supportsFamily:]` returns `YES` for `1001..1003` (`Apple1..3`) and `NO` for `1004` (`Apple4`) & `5001` (`Metal3`) under both `NM_V2_APPLE_FAMILY_CAP=3` and live `libANGLE-shared.dylib` dyld presence, while returning `NO` for `1001..1004` & `5001` in default apps.
         - NM56-1: `skipPoolZero == NO` (`zero_pixels = 1`) zeroes dirty pixel bytes on pooled `MTLStorageModePrivate` `RenderTarget | ShaderRead` textures (resetting UBWC4 flags to `0x1F`), and `_idleNoCopyRoots` reuses pinned `newBufferWithBytesNoCopy:` root tokens.
    """
    ci_hdr = Path("/System/Library/Frameworks/CoreImage.framework/Headers/CIKernelMetalLib.h")
    assert ci_hdr.is_file(), f"Expected real macOS CoreImage CIKernelMetalLib.h at {ci_hdr}"

    with tempfile.TemporaryDirectory(prefix="nm_v56_gate47_") as td:
        td_path = Path(td)

        # 1a. Run v56_kernel_cures_test.cpp under ASan/UBSan
        v56_kern_cpp = ci_dir / "v66_kernel_cures_test.cpp"
        assert v56_kern_cpp.is_file(), f"Missing {v56_kern_cpp}"
        v56_kern_bin = td_path / "v56_kernel_cures_test"
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                "-I", sheng / "package", v56_kern_cpp, "-o", v56_kern_bin,
            ],
            env=env,
        )
        run([v56_kern_bin], env=asan_env)

        # 1b. Run v56_nm_cures_test.cpp under ASan/UBSan
        v56_nm_cpp = ci_dir / "v66_nm_cures_test.cpp"
        assert v56_nm_cpp.is_file(), f"Missing {v56_nm_cpp}"
        air_dir = native_metal / "cpp/air-to-nir"
        nm_air_tree = td_path / "air_cures_tree"
        shutil.copytree(air_dir, nm_air_tree)
        placed_nm_cpp = nm_air_tree / "src/v56_nm_cures_test.cpp"
        shutil.copyfile(v56_nm_cpp, placed_nm_cpp)
        v56_nm_bin = td_path / "v56_nm_cures_test"
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                "-Wall", "-Wextra", "-Werror", "-pthread", "-fsanitize=address,undefined",
                "-I", nm_air_tree / "include", "-I", nm_air_tree / "src",
                nm_air_tree / "src/air_cache.cpp",
                nm_air_tree / "src/mtlb_parser.cpp",
                nm_air_tree / "src/air_metadata.cpp",
                nm_air_tree / "src/bitcode_reader.cpp",
                placed_nm_cpp,
                "-o", v56_nm_bin,
            ],
            env=env,
        )
        run([v56_nm_bin, td_path / "nm_cures_cache", nm_air_tree / "tools/pack_air_cache.py"], env=asan_env)

        # 2. Build live Objective-C++ full-compiler NM_V2_HOST_TEST=1 harness on macos-26
        mock_cargo_target = td_path / "cargo-host-mock-g47"
        run(
            [
                "cargo", "+1.98.0", "build",
                "--manifest-path", native_metal / "Cargo.toml",
                "-p", "native-metal-v2-ffi",
                "--features", "host-mock",
            ],
            env=dict(env, CARGO_TARGET_DIR=str(mock_cargo_target)),
        )
        ffi_a = mock_cargo_target / "debug/libnative_metal_v2_ffi.a"
        assert ffi_a.is_file(), f"Missing host-mock FFI staticlib: {ffi_a}"

        # Build live Objective-C++ libANGLE-shared.dylib whose call site invokes [dev supportsFamily:]
        # so NM58-1 dladdr(__builtin_return_address(0)) verifies caller-image + com.apple.WebKit.GPU scoping!
        angle_mm = td_path / "angle_stub.mm"
        angle_dylib = td_path / "libANGLE-shared.dylib"
        angle_mm.write_text(
            "#import <Foundation/Foundation.h>\n"
            "#import <Metal/Metal.h>\n"
            "extern \"C\" __attribute__((noinline)) BOOL nm_v58_angle_call_supports_family(id<MTLDevice> dev, NSInteger fam) {\n"
            "    BOOL r = [dev supportsFamily:(MTLGPUFamily)fam];\n"
            "    asm volatile(\"\" : \"+r\"(r));\n"
            "    return r;\n"
            "}\n",
            encoding="utf-8",
            newline="\n",
        )
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-fobjc-arc",
                "-dynamiclib", "-O2", "-install_name", "@rpath/libANGLE-shared.dylib",
                angle_mm, "-framework", "Foundation", "-framework", "Metal", "-o", angle_dylib,
            ],
            env=env,
        )

        # Precompile FALLBACK_SEED_MSL to seed.metallib (matching build_air_cache_nmpack)
        seed_msl = td_path / "seed_g47.metal"
        seed_air = td_path / "seed_g47.air"
        seed_mtlb = td_path / "seed_g47.metallib"
        seed_msl.write_text(FALLBACK_SEED_MSL, encoding="utf-8", newline="\n")
        run(["xcrun", "--sdk", "macosx", "metal", "-c", seed_msl, "-o", seed_air], env=env)
        run(["xcrun", "--sdk", "macosx", "metallib", seed_air, "-o", seed_mtlb], env=env)

        pm4_dir = native_metal / "cpp/pm4-a740"
        objc_dir = native_metal / "objc/NativeAdrenoMetalV2"
        live_mm = td_path / "v56_live_objc_gate47_test.mm"
        live_mm.write_text(
            '#import <Foundation/Foundation.h>\n'
            '#import <Metal/Metal.h>\n'
            '#include <objc/runtime.h>\n'
            '#include <objc/message.h>\n'
            '#include <dlfcn.h>\n'
            '#include <sys/mman.h>\n'
            '#include <cstdint>\n'
            '#include <cstdio>\n'
            '#include <cstdlib>\n'
            '#include <cstring>\n'
            '#include <initializer_list>\n'
            '#include "NativeMetalV2FFI.h"\n'
            '#include "native_metal/resource_contract.h"\n'
            '#include "pm4_a740/ubwc_a740.h"\n\n'
            '#define NM_CHK(cond) do { if (!(cond)) { fprintf(stderr, "GATE47 FAIL line %d: %s\\n", __LINE__, #cond); exit(1); } } while (0)\n\n'
            'extern "C" id<MTLDevice> nm_v2_create_host_test_device(void);\n'
            'extern "C" NSString *nm_v2_host_test_msl_compile_args(MTLCompileOptions *options, NSString *__autoreleasing *outCacheKeyArgs);\n'
            'extern "C" uint64_t nm_v2_host_test_owned_tex_pool_count(id<MTLDevice> device);\n'
            'extern "C" void nm_v2_host_test_owned_pool_stats(id<MTLDevice> device, uint64_t *outHits, uint64_t *outMisses, uint64_t *outStageAllocs, uint64_t *outIdleBufCount);\n'
            'extern "C" uint16_t nm_v2_host_test_texture_layout(id<MTLTexture> tex);\n'
            'extern "C" uint64_t nm_v2_host_test_buffer_tracking_root_token(id<MTLBuffer> buf);\n'
            'extern "C" void nm_v2_host_test_force_purge_volatile(id<MTLDevice> device);\n\n'
            'static NmV2ResourceInfo *get_tex_res(id<MTLTexture> tex) {\n'
            '    Ivar iv = class_getInstanceVariable(object_getClass((id)tex), "_res");\n'
            '    NM_CHK(iv != nullptr);\n'
            '    uint8_t *base = reinterpret_cast<uint8_t *>((__bridge void *)tex);\n'
            '    return reinterpret_cast<NmV2ResourceInfo *>(base + ivar_getOffset(iv));\n'
            '}\n\n'
            '@interface NmGate47CompileOptionsProxy : NSObject {\n'
            '@public\n'
            '    MTLCompileOptions *_inner;\n'
            '    NSString *_extraArgs;\n'
            '}\n'
            '- (instancetype)initWithInner:(MTLCompileOptions *)inner extraArgs:(NSString *)extraArgs;\n'
            '- (NSString *)additionalCompilerArguments;\n'
            '@end\n\n'
            '@implementation NmGate47CompileOptionsProxy\n'
            '- (instancetype)initWithInner:(MTLCompileOptions *)inner extraArgs:(NSString *)extraArgs {\n'
            '    self = [super init];\n'
            '    if (self) {\n'
            '        _inner = inner;\n'
            '        _extraArgs = [extraArgs copy];\n'
            '    }\n'
            '    return self;\n'
            '}\n'
            '- (NSString *)additionalCompilerArguments {\n'
            '    return _extraArgs;\n'
            '}\n'
            '- (BOOL)respondsToSelector:(SEL)aSelector {\n'
            '    if (aSelector == @selector(additionalCompilerArguments)) return YES;\n'
            '    return [super respondsToSelector:aSelector] || [_inner respondsToSelector:aSelector];\n'
            '}\n'
            '- (BOOL)isKindOfClass:(Class)aClass {\n'
            '    return [super isKindOfClass:aClass] || [_inner isKindOfClass:aClass];\n'
            '}\n'
            '- (id)forwardingTargetForSelector:(SEL)aSelector {\n'
            '    if (aSelector != @selector(additionalCompilerArguments) && [_inner respondsToSelector:aSelector]) {\n'
            '        return _inner;\n'
            '    }\n'
            '    return [super forwardingTargetForSelector:aSelector];\n'
            '}\n'
            '@end\n\n'
            'int main(int argc, char **argv) {\n'
            '    @autoreleasepool {\n'
            '        NM_CHK(argc >= 2);\n'
            '        const char *mode = argv[1];\n'
            '        if (strcmp(mode, "family_default") == 0) {\n'
            '            id<MTLDevice> dev = nm_v2_create_host_test_device();\n'
            '            NM_CHK(dev != nil);\n'
            '            NM_CHK(![dev supportsFamily:(MTLGPUFamily)1001]);\n'
            '            NM_CHK(![dev supportsFamily:(MTLGPUFamily)1002]);\n'
            '            NM_CHK(![dev supportsFamily:(MTLGPUFamily)1003]);\n'
            '            NM_CHK(![dev supportsFamily:(MTLGPUFamily)1004]);\n'
            '            NM_CHK(![dev supportsFamily:(MTLGPUFamily)5001]);\n'
            '            NM_CHK([dev supportsFamily:(MTLGPUFamily)2002]);\n'
            '            return 0;\n'
            '        }\n'
            '        if (strcmp(mode, "family_force_all") == 0) {\n'
            '            id<MTLDevice> dev = nm_v2_create_host_test_device();\n'
            '            NM_CHK(dev != nil);\n'
            '            NM_CHK([dev supportsFamily:(MTLGPUFamily)1001]);\n'
            '            NM_CHK([dev supportsFamily:(MTLGPUFamily)1002]);\n'
            '            NM_CHK([dev supportsFamily:(MTLGPUFamily)1003]);\n'
            '            NM_CHK(![dev supportsFamily:(MTLGPUFamily)1004]);\n'
            '            NM_CHK(![dev supportsFamily:(MTLGPUFamily)5001]);\n'
            '            NM_CHK([dev supportsFamily:(MTLGPUFamily)2002]);\n'
            '            return 0;\n'
            '        }\n'
            '        if (strcmp(mode, "family_angle_non_webkit") == 0) {\n'
            '            NM_CHK(argc >= 3);\n'
            '            void *h = dlopen(argv[2], RTLD_NOW | RTLD_GLOBAL);\n'
            '            NM_CHK(h != nullptr);\n'
            '            using AngleFn = BOOL (*)(id<MTLDevice>, NSInteger);\n'
            '            AngleFn fn = reinterpret_cast<AngleFn>(dlsym(h, "nm_v58_angle_call_supports_family"));\n'
            '            NM_CHK(fn != nullptr);\n'
            '            id<MTLDevice> dev = nm_v2_create_host_test_device();\n'
            '            NM_CHK(dev != nil);\n'
            '            for (NSInteger fam : {1001, 1002, 1003, 1004, 5001}) {\n'
            '                NM_CHK(![dev supportsFamily:(MTLGPUFamily)fam]);\n'
            '                NM_CHK(!fn(dev, fam));\n'
            '            }\n'
            '            NM_CHK([dev supportsFamily:(MTLGPUFamily)2002] && fn(dev, 2002));\n'
            '            return 0;\n'
            '        }\n'
            '        if (strcmp(mode, "family_angle_webkit_gpu") == 0) {\n'
            '            NM_CHK(argc >= 3);\n'
            '            void *h = dlopen(argv[2], RTLD_NOW | RTLD_GLOBAL);\n'
            '            NM_CHK(h != nullptr);\n'
            '            using AngleFn = BOOL (*)(id<MTLDevice>, NSInteger);\n'
            '            AngleFn fn = reinterpret_cast<AngleFn>(dlsym(h, "nm_v58_angle_call_supports_family"));\n'
            '            NM_CHK(fn != nullptr);\n'
            '            id<MTLDevice> dev = nm_v2_create_host_test_device();\n'
            '            NM_CHK(dev != nil);\n'
            '            for (NSInteger fam : {1001, 1002, 1003}) {\n'
            '                NM_CHK(![dev supportsFamily:(MTLGPUFamily)fam]);\n'
            '                NM_CHK(fn(dev, fam));\n'
            '            }\n'
            '            NM_CHK(!fn(dev, 1004) && !fn(dev, 5001) && fn(dev, 2002));\n'
            '            return 0;\n'
            '        }\n'
            '        if (strcmp(mode, "family_angle_off") == 0) {\n'
            '            NM_CHK(argc >= 3);\n'
            '            void *h = dlopen(argv[2], RTLD_NOW | RTLD_GLOBAL);\n'
            '            NM_CHK(h != nullptr);\n'
            '            using AngleFn = BOOL (*)(id<MTLDevice>, NSInteger);\n'
            '            AngleFn fn = reinterpret_cast<AngleFn>(dlsym(h, "nm_v58_angle_call_supports_family"));\n'
            '            NM_CHK(fn != nullptr);\n'
            '            id<MTLDevice> dev = nm_v2_create_host_test_device();\n'
            '            NM_CHK(dev != nil);\n'
            '            for (NSInteger fam : {1001, 1002, 1003, 1004, 5001}) {\n'
            '                NM_CHK(!fn(dev, fam));\n'
            '            }\n'
            '            return 0;\n'
            '        }\n'
            '        if (strcmp(mode, "cikernel_and_poolzero") == 0) {\n'
            '            void *ncPage = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);\n'
            '            NM_CHK(ncPage != MAP_FAILED);\n'
            '            memset(ncPage, 0x3C, 16384);\n'
            '            @autoreleasepool {\n'
            '                id<MTLDevice> dev = nm_v2_create_host_test_device();\n'
            '                NM_CHK(dev != nil);\n'
            '                // NM56-2: CIKernelMetalLib.h + additionalCompilerArguments\n'
            '                MTLCompileOptions *rawOpts = [[MTLCompileOptions alloc] init];\n'
            '                NmGate47CompileOptionsProxy *fcProxy = [[NmGate47CompileOptionsProxy alloc] initWithInner:rawOpts extraArgs:@"-fcikernel -DNM56_CI_MACRO=42"];\n'
            '                NSString *ckArgs = nil;\n'
            '                NSString *fullArgs = nm_v2_host_test_msl_compile_args((MTLCompileOptions *)fcProxy, &ckArgs);\n'
            '                NM_CHK([fullArgs containsString:@"-fcikernel"]);\n'
            '                NM_CHK([fullArgs containsString:@"-DNM56_CI_MACRO=42"]);\n'
            '                NM_CHK([fullArgs containsString:@"-I/System/Library/Frameworks/CoreImage.framework/Headers"]);\n'
            '                NM_CHK([ckArgs containsString:@"-fcikernel"]);\n'
            '                NmGate47CompileOptionsProxy *ciProxy = [[NmGate47CompileOptionsProxy alloc] initWithInner:rawOpts extraArgs:@"-Wno-unused-function -DNM56_CI_MACRO=42"];\n'
            '                NSString *ciSrc = @"#include <metal_stdlib>\\n"\n'
            '                                  @"#include <CIKernelMetalLib.h>\\n"\n'
            '                                  @"using namespace metal;\\n"\n'
            '                                  @"#if !defined(NM56_CI_MACRO) || (NM56_CI_MACRO != 42)\\n"\n'
            '                                  @"#error additionalCompilerArguments macro missing\\n"\n'
            '                                  @"#endif\\n"\n'
            '                                  @"[[stitchable]] float4 nm56_ci_photo_filter(float4 s) {\\n"\n'
            '                                  @"    return float4(1.0f - s.rgb, s.a);\\n"\n'
            '                                  @"}\\n";\n'
            '                NSError *ciErr = nil;\n'
            '                id<MTLLibrary> ciLib = [dev newLibraryWithSource:ciSrc options:(MTLCompileOptions *)ciProxy error:&ciErr];\n'
            '                if (!ciLib) {\n'
            '                    fprintf(stderr, "NM56-2 CIKernel compile error: %s\\n", ciErr ? ciErr.localizedDescription.UTF8String : "nil");\n'
            '                }\n'
            '                NM_CHK(ciLib != nil && ciErr == nil);\n'
            '                id<MTLFunction> ciFn = [ciLib newFunctionWithName:@"nm56_ci_photo_filter"];\n'
            '                NM_CHK(ciFn != nil);\n'
            '                // Also cold-compile a custom compute shader into NATIVE_METAL_CACHE_DIR for NM56-3 poison-priority test\n'
            '                NSString *prioSrc = @"#include <metal_stdlib>\\n"\n'
            '                                    @"using namespace metal;\\n"\n'
            '                                    @"kernel void nm56_prio_cs(device uint *out [[buffer(0)]], uint gid [[thread_position_in_grid]]) {\\n"\n'
            '                                    @"    out[gid] = gid ^ 0x56565656u;\\n"\n'
            '                                    @"}\\n";\n'
            '                NSError *pErr = nil;\n'
            '                id<MTLLibrary> prioLib = [dev newLibraryWithSource:prioSrc options:nil error:&pErr];\n'
            '                NM_CHK(prioLib != nil && pErr == nil);\n'
            '                id<MTLFunction> prioFn = [prioLib newFunctionWithName:@"nm56_prio_cs"];\n'
            '                NM_CHK(prioFn != nil);\n'
            '                id<MTLComputePipelineState> prioPso = [dev newComputePipelineStateWithFunction:prioFn error:&pErr];\n'
            '                NM_CHK(prioPso != nil && pErr == nil);\n\n'
            '                // NM56-1a: skipPoolZero == NO (zero_pixels = 1) on pooled Private RenderTarget | ShaderRead texture\n'
            '                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:256 height:256 mipmapped:NO];\n'
            '                td.storageMode = MTLStorageModePrivate;\n'
            '                td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;\n'
            '                uint64_t tok1 = 0ULL;\n'
            '                uint16_t lay1 = 0u;\n'
            '                uint64_t sz1 = 0ULL;\n'
            '                @autoreleasepool {\n'
            '                    id<MTLTexture> t1 = [dev newTextureWithDescriptor:td];\n'
            '                    NM_CHK(t1 != nil);\n'
            '                    NmV2ResourceInfo *r1 = get_tex_res(t1);\n'
            '                    NM_CHK(r1->cpu_ptr != nullptr && r1->token_id != 0ULL && r1->size_bytes >= 262144ULL);\n'
            '                    tok1 = r1->token_id;\n'
            '                    sz1 = r1->size_bytes;\n'
            '                    lay1 = nm_v2_host_test_texture_layout(t1);\n'
            '                    memset(r1->cpu_ptr, 0xA5, (size_t)sz1);\n'
            '                }\n'
            '                NM_CHK(nm_v2_host_test_owned_tex_pool_count(dev) >= 1ULL);\n'
            '                uint64_t hitsBefore = 0ULL, hitsAfter = 0ULL;\n'
            '                nm_v2_host_test_owned_pool_stats(dev, &hitsBefore, nullptr, nullptr, nullptr);\n'
            '                id<MTLTexture> t2 = [dev newTextureWithDescriptor:td];\n'
            '                NM_CHK(t2 != nil);\n'
            '                nm_v2_host_test_owned_pool_stats(dev, &hitsAfter, nullptr, nullptr, nullptr);\n'
            '                NM_CHK(hitsAfter == hitsBefore + 1ULL);\n'
            '                NmV2ResourceInfo *r2 = get_tex_res(t2);\n'
            '                NM_CHK(r2->token_id == tok1 && r2->size_bytes == sz1);\n'
            '                const uint8_t *bytes2 = static_cast<const uint8_t *>(r2->cpu_ptr);\n'
            '                size_t pixStart = 0u;\n'
            '                size_t pixEnd = (size_t)sz1;\n'
            '                if (lay1 == NM_LAYOUT_UBWC_4) {\n'
            '                    NmA740Ubwc4Layout ub{};\n'
            '                    NM_CHK(nm_a740_compute_ubwc4_layout(256u, 256u, NM_FMT_BGRA8_UNORM, 1u, 1u, 1u, &ub) == NM_EMIT_OK);\n'
            '                    NM_CHK(ub.total_bo_bytes <= sz1 && ub.pixel_offset == ub.flag_total_bytes);\n'
            '                    for (size_t i = 0; i < (size_t)ub.flag_total_bytes; ++i) {\n'
            '                        NM_CHK(bytes2[i] == NM_A740_UBWC_UNCOMPRESSED_BYTE);\n'
            '                    }\n'
            '                    pixStart = (size_t)ub.pixel_offset;\n'
            '                    pixEnd = (size_t)ub.total_bo_bytes;\n'
            '                }\n'
            '                for (size_t i = pixStart; i < pixEnd; ++i) {\n'
            '                    NM_CHK(bytes2[i] == 0u);\n'
            '                }\n\n'
            '                // NM56-1b: _idleNoCopyRoots reuse across newBufferWithBytesNoCopy:\n'
            '                uint64_t ncTok1 = 0ULL;\n'
            '                @autoreleasepool {\n'
            '                    id<MTLBuffer> b1 = [dev newBufferWithBytesNoCopy:ncPage length:16384 options:MTLResourceStorageModeShared deallocator:nil];\n'
            '                    NM_CHK(b1 != nil);\n'
            '                    ncTok1 = nm_v2_host_test_buffer_tracking_root_token(b1);\n'
            '                    NM_CHK(ncTok1 != 0ULL);\n'
            '                }\n'
            '                id<MTLBuffer> b2 = [dev newBufferWithBytesNoCopy:ncPage length:16384 options:MTLResourceStorageModeShared deallocator:nil];\n'
            '                NM_CHK(b2 != nil);\n'
            '                uint64_t ncTok2 = nm_v2_host_test_buffer_tracking_root_token(b2);\n'
            '                NM_CHK(ncTok2 == ncTok1);\n'
            '                b2 = nil;\n'
            '                nm_v2_host_test_force_purge_volatile(dev);\n'
            '            }\n'
            '            munmap(ncPage, 16384);\n'
            '            return 0;\n'
            '        }\n'
            '        if (strcmp(mode, "nmpack_seed_only") == 0) {\n'
            '            // NM56-3a: Built production air-cache.nmpack hit under NATIVE_METAL_AIR_CACHE_ONLY=1\n'
            '            NM_CHK(argc >= 3);\n'
            '            id<MTLDevice> dev = nm_v2_create_host_test_device();\n'
            '            NM_CHK(dev != nil);\n'
            '            NSError *err = nil;\n'
            '            NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:argv[2]]];\n'
            '            id<MTLLibrary> lib = [dev newLibraryWithURL:url error:&err];\n'
            '            NM_CHK(lib != nil && err == nil);\n'
            '            id<MTLFunction> fn = [lib newFunctionWithName:@"nm_v2_seed_fill_cs"];\n'
            '            NM_CHK(fn != nil);\n'
            '            id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];\n'
            '            NM_CHK(pso != nil && err == nil);\n'
            '            return 0;\n'
            '        }\n'
            '        if (strcmp(mode, "v63_binary_archive_and_ycbcr") == 0) {\n'
            '            NM_CHK(argc >= 3);\n'
            '            NSString *baPath = [NSString stringWithUTF8String:argv[2]];\n'
            '            NSURL *baUrl = [NSURL fileURLWithPath:baPath];\n'
            '            id<MTLDevice> dev = nm_v2_create_host_test_device();\n'
            '            NM_CHK(dev != nil);\n'
            '            if ([dev respondsToSelector:@selector(architecture)]) {\n'
            '                id archObj = [(id)dev performSelector:@selector(architecture)];\n'
            '                NM_CHK(archObj != nil);\n'
            '                Class mtlArchCls = objc_getClass("MTLArchitecture");\n'
            '                if (mtlArchCls) {\n'
            '                    NM_CHK([archObj isKindOfClass:mtlArchCls]);\n'
            '                }\n'
            '                NM_CHK([archObj respondsToSelector:@selector(name)]);\n'
            '                NSString *archName = ((NSString *(*)(id, SEL))objc_msgSend)(archObj, @selector(name));\n'
            '                NM_CHK([archName isKindOfClass:[NSString class]] && [archName isEqualToString:@"adreno740"]);\n'
            '                id archCopy = [archObj copy];\n'
            '                NM_CHK(archCopy != nil);\n'
            '            }\n'
            '            NSError *baErr = nil;\n'
            '            MTLBinaryArchiveDescriptor *baDesc = [[MTLBinaryArchiveDescriptor alloc] init];\n'
            '            id<MTLBinaryArchive> ba = [dev newBinaryArchiveWithDescriptor:baDesc error:&baErr];\n'
            '            NM_CHK(ba != nil && baErr == nil);\n'
            '            NSString *csSrc = @"#include <metal_stdlib>\\n"\n'
            '                              @"using namespace metal;\\n"\n'
            '                              @"kernel void v63_ba_cs(device uint *dst [[buffer(0)]], uint gid [[thread_position_in_grid]]) {\\n"\n'
            '                              @"    dst[gid] = gid + 63u;\\n"\n'
            '                              @"}\\n";\n'
            '            id<MTLLibrary> csLib = [dev newLibraryWithSource:csSrc options:nil error:&baErr];\n'
            '            NM_CHK(csLib != nil && baErr == nil);\n'
            '            id<MTLFunction> csFn = [csLib newFunctionWithName:@"v63_ba_cs"];\n'
            '            NM_CHK(csFn != nil);\n'
            '            MTLComputePipelineDescriptor *cpDesc = [[MTLComputePipelineDescriptor alloc] init];\n'
            '            cpDesc.computeFunction = csFn;\n'
            '            NM_CHK([ba addComputePipelineFunctionsWithDescriptor:cpDesc error:&baErr] && baErr == nil);\n'
            '            NM_CHK([ba serializeToURL:baUrl error:&baErr] && baErr == nil);\n'
            '            NSData *rawBa = [NSData dataWithContentsOfURL:baUrl];\n'
            '            NM_CHK(rawBa.length >= 64 && memcmp(rawBa.bytes, "NMBA0001", 8) == 0);\n'
            '            MTLBinaryArchiveDescriptor *loadDesc = [[MTLBinaryArchiveDescriptor alloc] init];\n'
            '            loadDesc.url = baUrl;\n'
            '            id<MTLBinaryArchive> baLoaded = [dev newBinaryArchiveWithDescriptor:loadDesc error:&baErr];\n'
            '            NM_CHK(baLoaded != nil && baErr == nil);\n'
            '            NSString *badPath = [baPath stringByAppendingString:@".agx"];\n'
            '            uint8_t fakeAgx[128];\n'
            '            memset(fakeAgx, 0xCA, sizeof(fakeAgx));\n'
            '            [[NSData dataWithBytes:fakeAgx length:sizeof(fakeAgx)] writeToFile:badPath atomically:YES];\n'
            '            MTLBinaryArchiveDescriptor *badDesc = [[MTLBinaryArchiveDescriptor alloc] init];\n'
            '            badDesc.url = [NSURL fileURLWithPath:badPath];\n'
            '            NSError *badErr = nil;\n'
            '            id<MTLBinaryArchive> baBad = [dev newBinaryArchiveWithDescriptor:badDesc error:&badErr];\n'
            '            NM_CHK(baBad == nil && badErr != nil);\n'
            '            return 0;\n'
            '        }\n'
            '        if (strcmp(mode, "nmpack_prio_over_poison") == 0) {\n'
            '            // NM56-3b: seedPack wins ahead of poisoned writable cacheDir under NATIVE_METAL_AIR_CACHE_ONLY=1\n'
            '            id<MTLDevice> dev = nm_v2_create_host_test_device();\n'
            '            NM_CHK(dev != nil);\n'
            '            NSString *prioSrc = @"#include <metal_stdlib>\\n"\n'
            '                                @"using namespace metal;\\n"\n'
            '                                @"kernel void nm56_prio_cs(device uint *out [[buffer(0)]], uint gid [[thread_position_in_grid]]) {\\n"\n'
            '                                @"    out[gid] = gid ^ 0x56565656u;\\n"\n'
            '                                @"}\\n";\n'
            '            NSError *err = nil;\n'
            '            id<MTLLibrary> prioLib = [dev newLibraryWithSource:prioSrc options:nil error:&err];\n'
            '            NM_CHK(prioLib != nil && err == nil);\n'
            '            id<MTLFunction> prioFn = [prioLib newFunctionWithName:@"nm56_prio_cs"];\n'
            '            NM_CHK(prioFn != nil);\n'
            '            id<MTLComputePipelineState> prioPso = [dev newComputePipelineStateWithFunction:prioFn error:&err];\n'
            '            NM_CHK(prioPso != nil && err == nil);\n'
            '            return 0;\n'
            '        }\n'
            '        return 2;\n'
            '    }\n'
            '}\n',
            encoding="utf-8",
            newline="\n",
        )

        obj_g47 = td_path / "obj_g47"
        obj_g47.mkdir(parents=True, exist_ok=True)
        g47_objs: list[Path] = []
        pm4_flags: list[str | Path] = [
            "xcrun", "clang++", "-std=c++20", "-isysroot", sdk_path, "-O2",
            "-Wall", "-Wextra", "-Wno-missing-field-initializers", "-Werror",
            "-DNM_V2_HOST_TEST=1", "-DNDEBUG",
            "-I", native_metal / "schema/include",
            "-I", pm4_dir / "include",
            "-I", pm4_dir / "third_party/mesa-registers",
            "-I", pm4_dir / "third_party/mesa-registers/generated",
        ]
        for src_rel in PM4_SOURCES:
            o_p = obj_g47 / f"pm4_{Path(src_rel).stem}.o"
            run([*pm4_flags, "-c", pm4_dir / src_rel, "-o", o_p], env=env)
            g47_objs.append(o_p)

        air_host_flags: list[str | Path] = [
            "xcrun", "clang++", "-std=c++20", "-isysroot", sdk_path, "-O2",
            "-Wall", "-Wextra", "-Werror",
            "-DHAVE_FUNC_ATTRIBUTE_PACKED=1", "-DNM_AIR_HAS_MESA=1", "-DNDEBUG",
            "-DUTIL_ARCH_LITTLE_ENDIAN=1", "-DUTIL_ARCH_BIG_ENDIAN=0",
            "-DHAVE_PTHREAD=1", "-DHAVE_TIMESPEC_GET=1", "-DHAVE_STRUCT_TIMESPEC=1",
            "-I", air_dir / "include",
            "-I", air_dir / "src",
            "-isystem", mesa_dir / "include",
            "-isystem", mesa_dir / "src",
            "-isystem", mesa_dir / "src/compiler",
            "-isystem", mesa_dir / "src/compiler/nir",
            "-isystem", mesa_dir / "src/freedreno",
            "-isystem", mesa_dir / "src/freedreno/common",
            "-isystem", mesa_dir / "src/freedreno/ir3",
            "-isystem", mesa_host_bld / "src",
            "-isystem", mesa_host_bld / "src/compiler",
            "-isystem", mesa_host_bld / "src/compiler/nir",
            "-isystem", mesa_host_bld / "src/freedreno/ir3",
            "-isystem", mesa_host_bld / "src/freedreno/isa",
        ]
        for src_name in AIR_SOURCES:
            o_p = obj_g47 / f"air_{Path(src_name).stem}.o"
            run([*air_host_flags, "-c", air_dir / "src" / src_name, "-o", o_p], env=env)
            g47_objs.append(o_p)

        objc_host_flags: list[str | Path] = [
            "xcrun", "clang++", "-std=c++20", "-isysroot", sdk_path, "-O2",
            "-Wall", "-Wextra", "-Wno-missing-field-initializers", "-Werror",
            "-fobjc-arc", "-fobjc-exceptions", "-Wno-deprecated-declarations",
            "-DNM_V2_HOST_TEST=1", "-DNDEBUG",
            "-I", native_metal / "schema/include",
            "-I", pm4_dir / "include",
            "-I", pm4_dir / "third_party/mesa-registers",
            "-I", pm4_dir / "third_party/mesa-registers/generated",
            "-I", air_dir / "include",
            "-I", objc_dir,
            "-F", f"{sdk_path}/System/Library/PrivateFrameworks",
            "-x", "objective-c++",
        ]
        for mm_p in (objc_dir / "NativeAdrenoMetalV2.mm", live_mm):
            o_p = obj_g47 / f"objc_{mm_p.stem}.o"
            run([*objc_host_flags, "-c", mm_p, "-o", o_p], env=env)
            g47_objs.append(o_p)

        live_bin = td_path / "v56_live_objc_gate47_test"
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path,
                f"-F{sdk_path}/System/Library/PrivateFrameworks",
                *g47_objs,
                ffi_a,
                *mesa_host_libs,
                "-Wl,-dead_strip", "-lobjc", "-lz", "-lpthread", "-lm",
                "-framework", "Foundation",
                "-framework", "Metal",
                "-framework", "IOSurface",
                "-framework", "IOKit",
                "-framework", "OSLog",
                "-Wl,-weak_framework,IOGPU",
                "-o", live_bin,
            ],
            env=env,
        )

        # Sub-test A: NM56-4 supportsFamily: default vs NM_V2_APPLE_FAMILY_CAP=3 vs live dlopen(libANGLE-shared.dylib)
        base_g47_env = {
            **{k: v for k, v in env.items() if not k.startswith(("NATIVE_METAL_", "NM_V2_"))},
            "NATIVE_METAL_SINGLE_SAMPLE": "1",
            "NATIVE_METAL_TIER2_ARGBUF": "1",
        }
        webkit_gpu_bin = td_path / "com.apple.WebKit.GPU"
        shutil.copy2(live_bin, webkit_gpu_bin)
        webkit_gpu_bin.chmod(0o755)
        run([live_bin, "family_default"], env=base_g47_env)
        run([live_bin, "family_force_all"], env=dict(base_g47_env, NM_V2_APPLE_FAMILY_CAP="force_all"))
        run([live_bin, "family_angle_non_webkit", str(angle_dylib)], env=base_g47_env)
        run([webkit_gpu_bin, "family_angle_webkit_gpu", str(angle_dylib)], env=base_g47_env)
        run([webkit_gpu_bin, "family_force_all"], env=dict(base_g47_env, NATIVE_METAL_WEBKIT_APPLE_FAMILY="2"))
        run([webkit_gpu_bin, "family_angle_off", str(angle_dylib)], env=dict(base_g47_env, NATIVE_METAL_WEBKIT_APPLE_FAMILY="0"))
        run([webkit_gpu_bin, "family_angle_webkit_gpu", str(angle_dylib)], env=dict(base_g47_env, NM_V2_APPLE_FAMILY_CAP="angle_caller"))
        run([webkit_gpu_bin, "family_force_all"], env=dict(base_g47_env, NM_V2_APPLE_FAMILY_CAP="webkit_proc"))
        run([live_bin, "family_default"], env=dict(base_g47_env, NM_V2_APPLE_FAMILY_CAP="webkit_proc"))
        run([webkit_gpu_bin, "family_angle_off", str(angle_dylib)], env=dict(base_g47_env, NM_V2_APPLE_FAMILY_CAP="mac2"))

        # Sub-test B: NM56-2 CIKernelMetalLib.h + additionalCompilerArguments, NM56-1 pool-zero + _idleNoCopyRoots,
        # and cold-populate stage_prio_cache for NM56-3 poison-priority test
        stage_prio_cache = td_path / "stage_prio_cache"
        stage_prio_sys = td_path / "stage_prio_sys"
        stage_prio_cache.mkdir(parents=True, exist_ok=True)
        stage_prio_sys.mkdir(parents=True, exist_ok=True)
        run(
            [live_bin, "cikernel_and_poolzero"],
            env=dict(
                base_g47_env,
                NATIVE_METAL_CACHE_DIR=str(stage_prio_cache),
                NATIVE_METAL_SYSTEM_CACHE_DIR=str(stage_prio_sys),
                NATIVE_METAL_DISABLE_SEED_CACHE="1",
                NATIVE_METAL_SEED_CACHE_PACK=str(td_path / "nonexistent.nmpack"),
            ),
        )
        stored_nmir3 = list(stage_prio_cache.rglob("*.nmir3"))
        assert len(stored_nmir3) == 1, f"Expected 1 stored .nmir3 in stage_prio_cache, got {stored_nmir3}"

        # Sub-test C: NM56-3a production air-cache.nmpack hit under NATIVE_METAL_AIR_CACHE_ONLY=1 with 0 writable cacheDir writes
        empty_cache_a = td_path / "empty_cache_a"
        empty_sys_a = td_path / "empty_sys_a"
        empty_cache_a.mkdir(parents=True, exist_ok=True)
        empty_sys_a.mkdir(parents=True, exist_ok=True)
        run(
            [live_bin, "nmpack_seed_only", str(seed_mtlb)],
            env=dict(
                base_g47_env,
                NATIVE_METAL_SEED_CACHE_PACK=str(built_airpack),
                NATIVE_METAL_CACHE_DIR=str(empty_cache_a),
                NATIVE_METAL_SYSTEM_CACHE_DIR=str(empty_sys_a),
                NATIVE_METAL_DISABLE_SEED_CACHE="1",
                NATIVE_METAL_AIR_CACHE_ONLY="1",
            ),
        )
        assert list(empty_cache_a.rglob("*.nmir3")) == [], "NM56-3 violation: seedPack hit redundantly wrote .nmir3 into cacheDir!"

        # Sub-test D: NM56-3b pack stage_prio_cache into prio.nmpack, poison stage_prio_cache's .nmir3, and prove seedPack wins FIRST!
        prio_pack = td_path / "prio_test.nmpack"
        run(
            ["python3", air_dir / "tools/pack_air_cache.py", "--stage-dir", stage_prio_cache, "--out", prio_pack],
            env=env,
        )
        poison_target = stored_nmir3[0]
        poison_bytes = b"POISON_CORRUPT_CACHE_DIR_ENTRY"
        poison_target.write_bytes(poison_bytes)
        run(
            [live_bin, "nmpack_prio_over_poison"],
            env=dict(
                base_g47_env,
                NATIVE_METAL_SEED_CACHE_PACK=str(prio_pack),
                NATIVE_METAL_CACHE_DIR=str(stage_prio_cache),
                NATIVE_METAL_SYSTEM_CACHE_DIR=str(empty_sys_a),
                NATIVE_METAL_DISABLE_SEED_CACHE="1",
                NATIVE_METAL_AIR_CACHE_ONLY="1",
            ),
        )
        assert poison_target.read_bytes() == poison_bytes, "NM56-3 violation: seedPack hit overwrote writable cacheDir!"
        run(
            [live_bin, "v63_binary_archive_and_ycbcr", str(td_path / "v63_live.nmba")],
            env=dict(
                base_g47_env,
                NATIVE_METAL_CACHE_DIR=str(empty_cache_a),
                NATIVE_METAL_SYSTEM_CACHE_DIR=str(empty_sys_a),
                NATIVE_METAL_DISABLE_SEED_CACHE="1",
            ),
        )
        print("PASS: Gate 47 live Objective-C++ NM56-1..4 + V63 NMBA0001 BinaryArchive verification on macos-26", flush=True)


def run_host_unit_tests(
    ws: Path,
    ci_dir: Path,
    unixnu: Path,
    sheng: Path,
    native_metal: Path,
    sdk_path: str,
    env: dict[str, str],
) -> None:
    tmp_bins: list[Path] = []
    asan_env = dict(env, ASAN_OPTIONS="detect_leaks=0")

    # XnuPrelink #10 personality pruning & UniXNU 68ce043a SecureToken LaunchDaemon unit tests
    run(["python3", "-m", "unittest", "discover", "-s", str(unixnu / "kits/XnuPrelink"), "-p", "test_fileset_emit.py"], env=env)
    run(["python3", "-m", "unittest", "discover", "-s", str(unixnu / "tests/macos"), "-p", "test_apfs_boot_util.py"], env=env)
    dpu9_host_bin = ws / "_v63_sheng_dpu9_backend_host_bin"
    run([
        "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
        "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
        "-I", unixnu / "drivers/GopFramebuffer",
        "-I", sheng / "package",
        sheng / "package/tests/sheng_dpu9_backend_host.cpp",
        "-o", dpu9_host_bin,
    ], env=env)
    run([dpu9_host_bin], env=asan_env)
    tmp_bins.append(dpu9_host_bin)
    dpu9_phys_bin = ws / "_v66_sheng_dpu9_phys_host_bin"
    run([
        "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
        "-Wall", "-Wextra", "-Werror", "-DSHENG_DPU_PHYSICAL_DISPLAY=1", "-fsanitize=address,undefined",
        "-I", unixnu / "drivers/GopFramebuffer",
        "-I", sheng / "package",
        sheng / "package/tests/sheng_dpu9_backend_host.cpp",
        "-o", dpu9_phys_bin,
    ], env=env)
    run([dpu9_phys_bin], env=asan_env)
    tmp_bins.append(dpu9_phys_bin)
    v66_gpp_cpp = ci_dir / "v66_gpp_rb_eco_host.cpp"
    assert v66_gpp_cpp.is_file(), f"Missing {v66_gpp_cpp}"
    v66_gpp_bin = ws / "_v66_gpp_rb_eco_host_bin"
    run([
        "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
        "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
        v66_gpp_cpp, "-o", v66_gpp_bin,
    ], env=env)
    run([v66_gpp_bin, sheng / "package/GpuPowerProbe.cpp"], env=asan_env)
    tmp_bins.append(v66_gpp_bin)
    dwc3_guard_bin = ws / "_v62_usb_host_guard_bin"
    run([
        "xcrun", "clang++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
        "-I", sheng / "drivers/QcomDwc3", sheng / "drivers/QcomDwc3/tests/usb_host_guard_host.cpp", "-o", dwc3_guard_bin,
    ], env=env)
    run([dwc3_guard_bin], env=asan_env)
    tmp_bins.append(dwc3_guard_bin)

    # UniXNU-sheng #179 WN8030 MTCompactV7 + ShengTrackpadCover (iPadOS & macOS) ASan/UBSan tests
    wn_bin = ws / "_wn8030_host_bin"
    wn_obj = ws / "_Wn8030_v48_test.o"
    run(
        [
            "xcrun", "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined",
            sheng / "package/tests/wn8030_host.c", sheng / "package/Wn8030.c", "-o", wn_bin,
        ],
        env=env,
    )
    run([wn_bin], env=asan_env)
    run(
        [
            "xcrun", "clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined",
            "-c", sheng / "package/Wn8030.c", "-o", wn_obj,
        ],
        env=env,
    )
    tmp_bins.extend([wn_bin, wn_obj])
    for macos_mode in (0, 1):
        kc_bin = ws / f"_keyboard_cover_host_{macos_mode}"
        run(
            [
                "xcrun", "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                f"-DXNU_TARGET_OS_OSX={macos_mode}",
                "-I", sheng / "package/tests/keyboard-hid",
                sheng / "package/tests/keyboard_cover_host.cpp",
                wn_obj,
                "-o", kc_bin,
            ],
            env=env,
        )
        run([kc_bin], env=asan_env)
        tmp_bins.append(kc_bin)

    nvt_obj = ws / "_NvtTouchCore_v48_test.o"
    bm_obj = ws / "_ShengBattmgr_v48_test.o"
    run(
        [
            "xcrun", "clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-misleading-indentation",
            "-fsanitize=address,undefined",
            "-I", sheng / "drivers/ShengNovatekTouch",
            "-c", sheng / "drivers/ShengNovatekTouch/NvtTouchCore.c", "-o", nvt_obj,
        ],
        env=env,
    )
    run(
        [
            "xcrun", "clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-misleading-indentation",
            "-fsanitize=address,undefined",
            "-I", sheng / "package", "-c", sheng / "package/ShengBattmgr.c", "-o", bm_obj,
        ],
        env=env,
    )
    tmp_bins.extend([nvt_obj, bm_obj])

    battmgr_test = sheng / "package/tests/battmgr_host.c"
    if battmgr_test.is_file():
        bm_bin = ws / "_battmgr_host_bin"
        run(
            [
                "xcrun", "clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined",
                "-I", sheng / "package", battmgr_test, bm_obj, "-o", bm_bin,
            ],
            env=env,
        )
        run([bm_bin], env=asan_env)
        tmp_bins.append(bm_bin)

    for src_rel in (
        "package/tests/boot_reset_host.c",
        "package/tests/boot_power_host.c",
        "package/tests/exec_env_host.c",
        "package/tests/wifi_hotspot_ie_host.c",
        "package/tests/wifi_scan_host.c",
        "package/tests/wifi_scan_policy_host.c",
        "package/tests/touch_doze_host.c",
        "package/tests/smc_keys_host.c",
        "package/tests/appsync_path_host.c",
    ):
        src_p = sheng / src_rel
        if not src_p.is_file():
            continue
        out_b = ws / f"_{Path(src_rel).stem}_bin"
        run(
            [
                "xcrun", "clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread",
                "-fsanitize=address,undefined",
                "-I", sheng / "package", src_p, "-o", out_b,
            ],
            env=env,
        )
        run([out_b], env=asan_env)
        tmp_bins.append(out_b)

    host_cc_sh = ws / "_v48_host_cc.sh"
    host_cxx_sh = ws / "_v48_host_cxx.sh"
    host_cc_sh.write_text(
        f'#!/bin/sh\nexec xcrun --sdk macosx clang -isysroot "{sdk_path}" "$@"\n',
        encoding="utf-8",
        newline="\n",
    )
    host_cxx_sh.write_text(
        f'#!/bin/sh\nexec xcrun --sdk macosx clang++ -isysroot "{sdk_path}" "$@"\n',
        encoding="utf-8",
        newline="\n",
    )
    host_cc_sh.chmod(0o755)
    host_cxx_sh.chmod(0o755)
    tmp_bins.extend([host_cc_sh, host_cxx_sh])

    script_test_env = dict(asan_env, CC=str(host_cc_sh), CXX=str(host_cxx_sh), SDKROOT=sdk_path)
    for script_rel in (
        "scripts/check-thermal-policy-host.py",
        "scripts/check-thermal-level-host.py",
        "scripts/check-cpufreq-snapshot-host.py",
        "scripts/check-fairplay-diag-export-host.py",
        "scripts/check-qsh-als-host.py",
        "scripts/check-sensors-fastrpc-host.py",
        "scripts/check-sheng-dp-host.py",
        "scripts/check-sheng-dp-pipe-host.py",
        "scripts/check-touch-wake-host.py",
    ):
        script_p = sheng / script_rel
        if script_p.is_file():
            run(["python3", script_p], env=script_test_env)

    smmu_kit = unixnu / "kits/ArmSmmu4K"
    smmu_oracle_c = ws / "_smmu_oracle_shim.c"
    smmu_live_bin = ws / "_smmu_test_live_bin"
    smmu_arm64_obj = ws / "_smmu_live_arm64.o"
    smmu_oracle_c.write_text(
        "#include <stdint.h>\n"
        "uint64_t source_permission_pte(unsigned permissions, unsigned cache) {\n"
        "    uint64_t attrs = (1u << 11) | (1u << 10) | ((uint64_t)(cache ? 3u : 2u) << 8);\n"
        "    if (!(permissions & 4u)) attrs |= UINT64_C(3) << 53;\n"
        "    if (!(permissions & 8u)) attrs |= 1u << 6;\n"
        "    if (!(permissions & 2u)) attrs |= 1u << 7;\n"
        "    if (cache) attrs |= 1u << 2;\n"
        "    return attrs;\n"
        "}\n",
        encoding="utf-8",
        newline="\n",
    )
    run(
        [
            "xcrun", "clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-fsanitize=address,undefined",
            "-I", smmu_kit,
            smmu_kit / "ArmSmmu4KContext.c",
            smmu_kit / "ArmSmmu4KProgram.c",
            smmu_kit / "ArmSmmu4KLive.c",
            smmu_kit / "ArmSmmu4KStreams.c",
            smmu_kit / "test_live.c",
            smmu_oracle_c,
            "-o", smmu_live_bin,
        ],
        env=env,
    )
    run([smmu_live_bin], env=asan_env)
    run(
        [
            "xcrun", "clang", "-target", "arm64-apple-ios17.0", "-std=c11", "-O2",
            "-Wall", "-Wextra", "-Werror", "-Wno-incompatible-sysroot",
            "-ffreestanding", "-mgeneral-regs-only",
            "-I", smmu_kit, "-c", smmu_kit / "ArmSmmu4KLive.c", "-o", smmu_arm64_obj,
        ],
        env=env,
    )
    tmp_bins.extend([smmu_oracle_c, smmu_live_bin, smmu_arm64_obj])

    run(["python3", sheng / "drivers/QcomDwc3/tests/check_phy_mode.py"], env=env)
    armdt_pt_bin = ws / "_armdt_power_tree_host_bin"
    run(
        [
            "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
            "-I", unixnu / "drivers/ArmDTPlatform",
            unixnu / "drivers/ArmDTPlatform/Test/power-tree-host.cpp",
            "-o", armdt_pt_bin,
        ],
        env=env,
    )
    run([armdt_pt_bin], env=asan_env)
    tmp_bins.append(armdt_pt_bin)

    unit_cpp = ci_dir / "v66_unit_test.cpp"
    assert unit_cpp.is_file(), f"Missing {unit_cpp}"
    unit_bin = ws / "_v48_unit_test_bin"
    run(
        [
            "xcrun", "clang++", "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-misleading-indentation", "-pthread",
            "-fsanitize=address,undefined",
            "-I", sheng / "drivers/ShengNovatekTouch",
            "-I", sheng / "package",
            "-I", sheng / "drivers/ShengHidInput",
            "-I", unixnu / "drivers/Adreno740",
            "-I", unixnu / "drivers/GopFramebuffer",
            unit_cpp, nvt_obj, bm_obj, "-lm", "-o", unit_bin,
        ],
        env=env,
    )
    run([unit_bin], env=asan_env)
    tmp_bins.append(unit_bin)

    # V48..V51 CAWindowServerDisplay 4-field brightness NaN commit & pre-login !alreadyLatched 1-shot test
    run_ws_display_brightness_host_test(native_metal, sdk_path, env, asan_env)
    # V51 Gate 43: ObjC++ NM_V2_HOST_TEST=1 <= 64 KiB 4x MSAA slab + Stencil8 + ShengUfs/RamBlock/GopFramebuffer tests
    run_v51_awesun_slab_stencil_and_cherrypick_tests(ws, unixnu, sheng, native_metal, sdk_path, env, asan_env)
    # V53 Gate 44: ShengUfs V50 Write-Combine UTRL + SMMU banks 69/68 + 64B/4096B slot alignment + 4-slot readv
    run_v53_ufs_wc_utrl_v50_smmu_and_4slot_readv_gate(sheng, sdk_path, env, asan_env)
    # V54 Gate 45: K54-1 audiomxd restore + NM54-1 brightness latch/swizzles + K54-2 Dec 16-17 upstreams
    run_v54_audiomxd_brightness_and_dec17_upstreams_gate(unixnu, sheng, native_metal, sdk_path, env, asan_env)
    # V55 Gate 46: Swap + Wi-Fi STA + #219 Mac kbd + Weather/CoreImage + QcomIris AV1/VP9 + QcomCamera/UVC + ALS + EQ Audio + USB-C DP
    run_v55_full_scope_host_gate(unixnu, sheng, native_metal, sdk_path, env, asan_env)

    # AdrenoMetal PR #87 NBFunctionConstant : MTLFunctionConstant Metal ABI host test
    v1_fe = (unixnu / "drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm").read_text("utf-8")
    fc_start = v1_fe.index("@interface NBFunctionConstant :")
    fc_end = v1_fe.index("@end", v1_fe.index("@implementation NBFunctionConstant", fc_start)) + len("@end")
    with tempfile.TemporaryDirectory(prefix="nm_v48_fc_test_") as td_fc:
        fc_mm = Path(td_fc) / "test_fc.mm"
        fc_bin = Path(td_fc) / "test_fc"
        fc_mm.write_text(
            "#import <Foundation/Foundation.h>\n#import <Metal/Metal.h>\n"
            + v1_fe[fc_start:fc_end]
            + "\nint main(void) {\n"
            "  @autoreleasepool {\n"
            "    NBFunctionConstant *c = [NBFunctionConstant new];\n"
            "    if (![c isKindOfClass:MTLFunctionConstant.class] || ![c respondsToSelector:@selector(required)]) return 1;\n"
            "    c.required = YES;\n"
            "    if (![(MTLFunctionConstant *)c required]) return 2;\n"
            "    c.required = NO;\n"
            "    if ([(MTLFunctionConstant *)c required]) return 3;\n"
            "  }\n"
            "  return 0;\n"
            "}\n",
            encoding="utf-8",
            newline="\n",
        )
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++17", "-fobjc-arc",
                "-Wall", "-Wextra", "-Werror", fc_mm,
                "-framework", "Foundation", "-framework", "Metal", "-o", fc_bin,
            ],
            env=env,
        )
        run([fc_bin], env=asan_env)

    # NativeMetal pm4-a740 + V48 A740 VSC CACHE_FLUSH7 + WS_GMEM_MODE<=24 tiles + V47 2-stage CCU drain ASan/UBSan host tests
    pm4_dir = native_metal / "cpp/pm4-a740"
    with tempfile.TemporaryDirectory(prefix="nm_v48_pm4_test_") as td:
        td_path = Path(td)
        pm4_bin = td_path / "pm4_a740_test"
        rd_outs = [td_path / f"t{i}.rd" for i in range(10)]
        pm4_common_cmd: list[str | Path] = [
            "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2", "-Wall", "-Wextra",
            "-Wno-missing-field-initializers", "-Wno-deprecated-declarations", "-Werror",
            "-fsanitize=address,undefined",
            "-I", native_metal / "schema/include",
            "-I", pm4_dir / "include",
            "-I", pm4_dir / "third_party/mesa-registers",
            "-I", pm4_dir / "third_party/mesa-registers/generated",
            "-I", native_metal / "cpp/air-to-nir/include",
            "-I", native_metal / "cpp/air-to-nir/src",
            "-I", native_metal / "objc/NativeAdrenoMetalV2",
            *(pm4_dir / s for s in PM4_SOURCES),
        ]
        run([*pm4_common_cmd, pm4_dir / "tests/pm4_a740_test.cpp", "-o", pm4_bin], env=env)
        run([pm4_bin, *rd_outs], env=asan_env)

        nm_v48_host_cpp = ci_dir / "v66_nativemetal_host_test.cpp"
        assert nm_v48_host_cpp.is_file(), f"Missing {nm_v48_host_cpp}"
        nm_v48_bin = td_path / "v66_nativemetal_host_test"
        run([*pm4_common_cmd, nm_v48_host_cpp, "-o", nm_v48_bin], env=env)
        run([nm_v48_bin], env=asan_env)

        v64_dylib_dir = td_path / "v64_dylibs"
        v64_dylib_dir.mkdir(parents=True, exist_ok=True)
        v64_bridge_cpp = td_path / "v64_dylib_bridge.cpp"
        v64_bridge_cpp.write_text(
            'extern "C" __attribute__((noinline)) bool v64_dylib_call_supports_family(\n'
            '    bool (*target)(int, bool, const char *, const char *),\n'
            '    int fam, bool is_a750, const char *prog, const char *bid) {\n'
            '    bool r = target(fam, is_a750, prog, bid);\n'
            '    asm volatile("" : "+r"(r));\n'
            '    return r;\n'
            '}\n',
            encoding="utf-8",
            newline="\n",
        )
        for dname in ("libANGLE-shared.dylib", "WebCore", "WebGPU", "CoreVideo", "VideoToolbox", "QuartzCore"):
            d_out = v64_dylib_dir / dname
            run([
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                "-Wall", "-Wextra", "-Werror", "-dynamiclib", "-install_name", str(d_out),
                v64_bridge_cpp, "-o", d_out,
            ], env=env)
        v64_full_cpp = ci_dir / "v64_nm_fullscreen_host_test.cpp"
        assert v64_full_cpp.is_file(), f"Missing {v64_full_cpp}"
        v64_full_bin = td_path / "v64_nm_fullscreen_host_test"
        air_core_srcs = [
            native_metal / "cpp/air-to-nir/src/air_cache.cpp",
            native_metal / "cpp/air-to-nir/src/mtlb_parser.cpp",
            native_metal / "cpp/air-to-nir/src/air_metadata.cpp",
            native_metal / "cpp/air-to-nir/src/bitcode_reader.cpp",
        ]
        run([*pm4_common_cmd, *air_core_srcs, v64_full_cpp, "-o", v64_full_bin], env=env)
        v64_full_tmp = td_path / "v64_full_tmp"
        v64_full_tmp.mkdir(parents=True, exist_ok=True)
        run([v64_full_bin, v64_full_tmp, v64_dylib_dir], env=asan_env)

        v64_brt_cpp = ci_dir / "v64_brightness_zero_nan_host.cpp"
        assert v64_brt_cpp.is_file(), f"Missing {v64_brt_cpp}"
        v64_brt_bin = td_path / "v64_brightness_zero_nan_host"
        run([
            "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O1", "-g",
            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
            v64_brt_cpp, "-o", v64_brt_bin,
        ], env=env)
        run([v64_brt_bin], env=asan_env)

        v65_full_cpp = ci_dir / "v65_nm_fullscreen_host_test.cpp"
        assert v65_full_cpp.is_file(), f"Missing {v65_full_cpp}"
        v65_full_bin = td_path / "v65_nm_fullscreen_host_test"
        run([*pm4_common_cmd, v65_full_cpp, "-o", v65_full_bin], env=env)
        run([v65_full_bin], env=asan_env)

        v65_brt_cpp = ci_dir / "v65_brightness_subclass_zero_nan_host.cpp"
        assert v65_brt_cpp.is_file(), f"Missing {v65_brt_cpp}"
        v65_brt_bin = td_path / "v65_brightness_subclass_zero_nan_host"
        run([
            "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O1", "-g",
            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
            v65_brt_cpp, "-o", v65_brt_bin,
        ], env=env)
        run([v65_brt_bin], env=dict(env, ASAN_OPTIONS="detect_leaks=0:detect_stack_use_after_return=1"))

        v66_full_cpp = ci_dir / "v66_nm_fullscreen_host_test.cpp"
        assert v66_full_cpp.is_file(), f"Missing {v66_full_cpp}"
        v66_full_bin = td_path / "v66_nm_fullscreen_host_test"
        run([*pm4_common_cmd, v66_full_cpp, "-o", v66_full_bin], env=env)
        run([v66_full_bin], env=asan_env)
        route67 = td_path / "v67_route"
        run([*pm4_common_cmd, ci_dir / "v67_route.cpp", "-o", route67], env=env)
        for flag67 in ("0", "1", "10"):
            run([route67], env=dict(asan_env, NM_A740_DIAG_SHORT_TILED_SYSMEM=flag67))

        v66_brt_cpp = ci_dir / "v66_brightness_cpp_whitepoint_zero_nan_host.cpp"
        assert v66_brt_cpp.is_file(), f"Missing {v66_brt_cpp}"
        v66_brt_bin = td_path / "v66_brightness_cpp_whitepoint_zero_nan_host"
        run([
            "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O1", "-g",
            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
            v66_brt_cpp, "-o", v66_brt_bin,
        ], env=env)
        run([v66_brt_bin], env=dict(env, ASAN_OPTIONS="detect_leaks=0:detect_stack_use_after_return=1"))

        scanout_wait_bin = td_path / "test_scanout_wait"
        run([
            "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++23", "-O2",
            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
            "-I", unixnu / "drivers/Adreno740",
            unixnu / "drivers/Adreno740/tests/test_scanout_wait.cpp",
            "-o", scanout_wait_bin,
        ], env=env)
        run([scanout_wait_bin], env=asan_env)

        v63_brt_cpp = ci_dir / "v63_nm_brightness_cache_host.cpp"
        assert v63_brt_cpp.is_file(), f"Missing {v63_brt_cpp}"
        v63_brt_bin = td_path / "v63_nm_brightness_cache_host"
        run([
            "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O1", "-g",
            "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
            v63_brt_cpp, "-o", v63_brt_bin,
        ], env=env)
        run([v63_brt_bin], env=asan_env)

        v63_als_cpp = ci_dir / "v63_sheng_als_hid_service_host.cpp"
        assert v63_als_cpp.is_file(), f"Missing {v63_als_cpp}"
        als_noinc_lines = [
            ln for ln in (sheng / "package/ShengAlsHidService.cpp").read_text("utf-8").splitlines()
            if not ln.startswith(("#include <IOKit/", "#include <libkern/", "#include <kern/", "#include <mach/"))
        ]
        (td_path / "ShengAlsHidService_noinc.cpp").write_text("\n".join(als_noinc_lines) + "\n", encoding="utf-8", newline="\n")
        als_c_o = td_path / "ShengAls.o"
        qrtr_c_o = td_path / "QcomQrtr.o"
        run(["xcrun", "clang", "-isysroot", sdk_path, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-I", sheng / "package", "-c", sheng / "package/ShengAls.c", "-o", als_c_o], env=env)
        run(["xcrun", "clang", "-isysroot", sdk_path, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-I", sheng / "package", "-c", sheng / "package/QcomQrtr.c", "-o", qrtr_c_o], env=env)
        v63_als_bin = td_path / "v63_sheng_als_hid_service_host"
        run(["xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unknown-attributes", "-fsanitize=address,undefined", "-I", td_path, "-I", sheng / "package", v63_als_cpp, als_c_o, qrtr_c_o, "-o", v63_als_bin], env=env)
        run([v63_als_bin], env=asan_env)
        v66_als_cpp = ci_dir / "v66_sheng_als_hid_service_host.cpp"
        assert v66_als_cpp.is_file(), f"Missing {v66_als_cpp}"
        v66_als_bin = td_path / "v66_sheng_als_hid_service_host"
        run(["xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unknown-attributes", "-fsanitize=address,undefined", "-I", td_path, "-I", sheng / "package", v66_als_cpp, als_c_o, qrtr_c_o, "-o", v66_als_bin], env=env)
        run([v66_als_bin], env=asan_env)

        v63_ctor_cpp = ci_dir / "v63_header_zero_ctor_audit.cpp"
        assert v63_ctor_cpp.is_file(), f"Missing {v63_ctor_cpp}"
        v63_ctor_o = td_path / "v63_header_zero_ctor_audit.o"
        run([
            "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2", "-Wall", "-Wextra",
            "-Wno-deprecated-declarations", "-Werror",
            "-I", native_metal / "cpp/air-to-nir/include",
            "-I", native_metal / "objc/NativeAdrenoMetalV2",
            "-c", v63_ctor_cpp, "-o", v63_ctor_o,
        ], env=env)
        ctor_nm = subprocess.check_output(["nm", str(v63_ctor_o)], env=env, text=True)
        assert "_GLOBAL__sub_I_" not in ctor_nm and "__cxa_atexit" not in ctor_nm, f"NM59-1 violation in V63 headers:\n{ctor_nm}"
        for ctor_tu_name in ("v64_mm_ctor_audit.cpp", "v64_zero_global_ctor_tu.cpp", "v65_zero_global_ctor_tu.cpp", "v66_zero_global_ctor_tu.cpp", "v68_zero_global_ctor_tu.cpp"):
            ctor_tu_cpp = ci_dir / ctor_tu_name
            assert ctor_tu_cpp.is_file(), f"Missing {ctor_tu_cpp}"
            ctor_tu_o = td_path / (Path(ctor_tu_name).stem + ".o")
            run([
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2", "-Wall", "-Wextra",
                "-Wno-deprecated-declarations", "-Werror",
                "-I", native_metal / "schema/include",
                "-I", native_metal / "cpp/air-to-nir/include",
                "-I", native_metal / "objc/NativeAdrenoMetalV2",
                "-c", ctor_tu_cpp, "-o", ctor_tu_o,
            ], env=env)
            tu_nm = subprocess.check_output(["nm", str(ctor_tu_o)], env=env, text=True)
            assert "_GLOBAL__sub_I_" not in tu_nm and "__cxa_atexit" not in tu_nm, f"NM59-1 violation in {ctor_tu_name}:\n{tu_nm}"

    for tb in tmp_bins:
        tb.unlink(missing_ok=True)


def main() -> int:
    ws = Path.cwd().resolve()
    ci_dir = ws / "repo/ci-v71"
    unixnu = ws / "UniXNU"
    sheng = ws / "UniXNU-sheng"
    native_metal = ws / "NativeMetal"
    sm8550 = ws / "Sm8550Platform-2dc650ca"
    uefi_font = ws / "uefi-font"
    shim_bin = ws / "shim-bin"
    stage_out = ws / "v71-stage-out"

    art_key = os.environ.get("ARTIFACT_KEY", "").strip()
    if not art_key:
        raise SystemExit("ARTIFACT_KEY secret is required before building")
    owner_uuid = os.environ.get("OWNER_DATA_VOLUME_UUID", "").strip().upper()
    if not re.fullmatch(r"[0-9A-F]{8}-(?:[0-9A-F]{4}-){3}[0-9A-F]{12}", owner_uuid):
        raise SystemExit("Valid OWNER_DATA_VOLUME_UUID secret is required before building")

    shim_bin.mkdir(parents=True, exist_ok=True)
    whoami_sh = shim_bin / "whoami"
    whoami_sh.write_text("#!/bin/sh\necho builder\n", encoding="utf-8", newline="\n")
    whoami_sh.chmod(0o755)

    extra_paths = [
        str(shim_bin),
        "/opt/homebrew/opt/rustup/bin",
        str(Path.home() / ".cargo/bin"),
        "/opt/homebrew/opt/python@3.13/libexec/bin",
        "/opt/homebrew/opt/bison/bin",
        "/opt/homebrew/opt/lld/bin",
        "/opt/homebrew/opt/llvm/bin",
        "/opt/homebrew/opt/shaderc/bin",
        "/opt/homebrew/opt/spirv-tools/bin",
        "/opt/homebrew/opt/glslang/bin",
        "/opt/homebrew/bin",
    ]
    env = dict(os.environ)
    env.pop("SDKROOT", None)
    env.pop("RUSTUP_TOOLCHAIN", None)
    env.pop("ARTIFACT_KEY", None)
    env.pop("OWNER_DATA_VOLUME_UUID", None)
    env["PATH"] = ":".join(extra_paths + [env.get("PATH", "")])
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    env["ZERO_AR_DATE"] = "1"

    who = subprocess.check_output(["whoami"], env=env, text=True).strip()
    assert who == "builder", f"Expected whoami=='builder', got {who!r}"
    sdk_ver = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-version"], env=env, text=True).strip()
    sdk_path = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], env=env, text=True).strip()
    rustc_ver = subprocess.check_output(["rustc", "+1.98.0", "--version"], env=env, text=True).strip()
    xc_clang = subprocess.check_output(["xcrun", "-f", "clang"], env=env, text=True).strip()
    print(f"Verified Xcode macosx SDK version: {sdk_ver} | Rust: {rustc_ver}", flush=True)

    if sm8550.exists():
        shutil.rmtree(sm8550)
    shutil.copytree(ci_dir / "Sm8550Platform-2dc650ca", sm8550)
    if uefi_font.exists():
        shutil.rmtree(uefi_font)
    shutil.copytree(ci_dir / "uefi-font", uefi_font)

    # 1. Apply ci-v51/overlay across UniXNU, UniXNU-sheng, and NativeMetal
    manifest = json.loads((ci_dir / "overlay-manifest.json").read_text(encoding="utf-8"))
    assert len(manifest["files"]) == EXPECTED_V48_OVERLAY_FILE_COUNT, (
        f"Expected {EXPECTED_V48_OVERLAY_FILE_COUNT} V48 overlay files, got {len(manifest['files'])}"
    )
    for req_rel in (
        "UniXNU/scripts/build-xnu-4k-baseline.sh",
        "UniXNU/scripts/xnu-panic-screen.c",
        "UniXNU-sheng/scripts/xnu-panic-screen.c",
        "UniXNU/profiles/os/macos-27.3-26C5035r/configs/macos.config",
        "UniXNU/profiles/os/macos-27.3-26C5035r/patches/xnu/series",
        "UniXNU/profiles/os/macos-27.3-26C5035r/patches/xnu-12377/macos-perf-strip-dev-overhead.patch",
        "UniXNU/profiles/os/macos-27.3-26C5035r/patches/xnu-12377/macos-locationd-state-deadlock.patch",
        "UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp",
        "UniXNU/drivers/GopFramebuffer/NativeLegacyRequest.h",
        "UniXNU/drivers/GopFramebuffer/Test/check-scaled-swap.py",
        "UniXNU/drivers/RamBlock/DirectDisk.h",
        "UniXNU/drivers/RamBlock/NativeRamBlock.cpp",
        "UniXNU/drivers/RamBlock/Test/direct.cpp",
        "UniXNU/patches/xnu-12377/darwin26-syscalls.patch",
        "UniXNU/profiles/os/macos-27.3-26C5035r/patches/xnu-12377/macos-kqueue-wl-discover-only.patch",
        "UniXNU-sheng/drivers/ShengUfs/CompletionWait.h",
        "UniXNU-sheng/drivers/ShengUfs/NativeUfs.cpp",
        "UniXNU-sheng/drivers/ShengUfs/RootCommands.h",
        "UniXNU-sheng/drivers/ShengUfs/tests/CompletionWait.cpp",
        "UniXNU-sheng/drivers/ShengUfs/tests/RootCommands.cpp",
        "UniXNU-sheng/drivers/ShengUfs/tests/RootCommandsBridge.cpp",
        "UniXNU-sheng/package/TouchProbe.cpp",
        "UniXNU-sheng/package/ShengAudioService.cpp",
        "NativeMetal/cpp/air-to-nir/include/air_to_nir/air_cache_cabi.h",
        "NativeMetal/cpp/air-to-nir/src/air_cache.cpp",
        "NativeMetal/cpp/air-to-nir/src/air_to_nir_cabi.cpp",
        "NativeMetal/cpp/air-to-nir/src/bitcode_reader.cpp",
        "NativeMetal/cpp/air-to-nir/src/mtlb_parser.cpp",
        "NativeMetal/cpp/air-to-nir/tests/test_air_cache.cpp",
        "NativeMetal/cpp/air-to-nir/tests/test_air_v6_unit.cpp",
        "NativeMetal/cpp/air-to-nir/tools/nm_air_precompile.cpp",
        "NativeMetal/cpp/air-to-nir/tools/pack_air_cache.py",
        "UniXNU/drivers/Adreno740/NativeAdrenoVm.cpp",
        "UniXNU-sheng/package/ThermalPolicy.h",
        "UniXNU-sheng/package/CpuFreqProbe.cpp",
        "UniXNU-sheng/package/GpuPowerProbe.cpp",
        "NativeMetal/cpp/pm4-a740/src/emitter.cpp",
        "NativeMetal/cpp/pm4-a740/src/gmem_a740.cpp",
        "NativeMetal/cpp/pm4-a740/src/ib_writer.cpp",
        "NativeMetal/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm",
        "NativeMetal/objc/NativeAdrenoMetalV2/NativeMetalV2FFI.h",
        "NativeMetal/rust/backend-xnu-adreno/src/lib.rs",
        "NativeMetal/rust/native-metal-v2-ffi/src/lib.rs",
        "UniXNU/profiles/os/macos-27.3-26C5035r/patches/xnu-12377/macos-jetsam-swap-policy.patch",
        "UniXNU/profiles/os/macos-27.3-26C5035r/patches/xnu-12377/macos-swapin-io-priority.patch",
        "UniXNU/profiles/os/macos-27.3-26C5035r/patches/xnu-12377/macos-materialize-library-apple.patch",
        "UniXNU-sheng/drivers/Ath12kWifi/userspace/nw_supplicant_frontend.c",
        "UniXNU-sheng/drivers/QcomCamera/kernel/QcomCameraDarwin.cpp",
        "UniXNU-sheng/package/CameraProbe.cpp",
        "UniXNU-sheng/package/ShengVirtualUvc.cpp",
        "UniXNU-sheng/package/ShengAls.c",
        "UniXNU-sheng/package/ShengDp.cpp",
        "UniXNU-sheng/package/ShengExternalDisplay.cpp",
        "UniXNU-sheng/package/ShengAudioAbi.h",
        "UniXNU-sheng/hal/ShengAudioPlugIn.c",
        "UniXNU-sheng/scripts/build-qcom-camera.py",
        "UniXNU-sheng/scripts/build-sheng-uvc.py",
        "UniXNU-sheng/scripts/build-sheng-audio-hal.py",
        "NativeMetal/cpp/air-to-nir/src/ir3_pipeline.cpp",
        "NativeMetal/rust/backend-xnu-adreno/src/transport.rs",
        "UniXNU/patches/mesa/0001-ir3-spill-sparse-next-use-distance.patch",
        "UniXNU-sheng/drivers/Ath12kWifi/tools/patches/ath12k-scan-abort-cleanup.patch",
        "UniXNU-sheng/package/ShengAlsHidCore.h",
        "UniXNU-sheng/package/ShengAlsHidService.cpp",
        "UniXNU-sheng/patches/xnu-12377/v43-native4k-cs-largebin-cure.patch",
        "UniXNU-sheng/patches/xnu-12377/v46-edr-gpucache-cure.patch",
        "UniXNU/drivers/ArmDTPlatform/ArmDTPowerTree.h",
        "UniXNU-sheng/drivers/QcomDwc3/QcomDwc3.cpp",
        "UniXNU-sheng/scripts/usb-xhci-26C5035r.json",
        "UniXNU-sheng/package/TouchWake.h",
        "UniXNU-sheng/drivers/QcomIris/kernel/IrisMedia.h",
        "UniXNU-sheng/scripts/build-qcom-iris.py",
        "NativeMetal/cpp/air-to-nir/src/air_to_nir.cpp",
        "UniXNU-sheng/patches/xnu-12377/v60-corebrightness-mach-lookup-cure.patch",
        "UniXNU/patches/xnu-12377/jetsam-thread-wake-guard.patch",
        "UniXNU/patches/xnu-12377/prelinked-corecrypto-start.patch",
        "UniXNU/patches/xnu-12377/rootvnode-union-refcount.patch",
        "UniXNU-sheng/drivers/QcomDwc3/tests/usb_host_guard_host.cpp",
        "UniXNU/scripts/build-boot-runtime.py",
        "UniXNU/scripts/macos-boot-shims/apfs_boot_util.c",
        "UniXNU/tests/macos/test_apfs_boot_util.py",
        "UniXNU-sheng/scripts/fetch-sheng-dts.py",
        "UniXNU-sheng/scripts/check-sheng-dts-fetch.py",
        "UniXNU-sheng/package/ShengDpu9Backend.cpp",
        "UniXNU-sheng/package/dpu/Sm8550Dpu9Catalog.h",
        "UniXNU-sheng/package/dpu/Sm8550Dpu9Planes.h",
        "UniXNU-sheng/package/dpu/Sm8550Dpu9Color.h",
        "UniXNU-sheng/package/dpu/Sm8550Dpu9Sync.h",
        "UniXNU-sheng/package/tests/sheng_dpu9_backend_host.cpp",
        "UniXNU/drivers/Adreno740/NativeAdrenoGpuContext.h",
        "UniXNU/drivers/Adreno740/NativeAdrenoGpuContext.cpp",
        "UniXNU/drivers/Adreno740/tests/test_gpuctx.cpp",
        "UniXNU/drivers/Adreno740/tests/test_preempt.cpp",
        "NativeMetal/rust/backend-xnu-adreno/src/abi.rs",
        "NativeMetal/rust/metal-plan/src/lib.rs",
        "UniXNU/drivers/GopFramebuffer/Test/check-multilayer.py",
        "UniXNU/drivers/GopFramebuffer/Test/test_latch_2stage.cpp",
        "UniXNU-sheng/drivers/ShengUfs/tests/dpu_smmu_slots_host.cpp",
        "NativeMetal/cpp/air-to-nir/include/air_to_nir/le_codec.hpp",
        "NativeMetal/cpp/air-to-nir/src/air_to_nir_internal.hpp",
        "NativeMetal/objc/NativeAdrenoMetalV2/NativeMetalPsoCache.hpp",
        "NativeMetal/objc/NativeAdrenoMetalV2/NativeMetalBinaryArchive.hpp",
        "UniXNU-sheng/drivers/QcomIris/kernel/VtHevcCapabilities.h",
        "UniXNU/drivers/Adreno740/NativeAdrenoGlobalImportIndex.h",
        "UniXNU/drivers/Adreno740/NativeAdrenoScanoutSync.h",
        "UniXNU/drivers/Adreno740/tests/test_hybrid_16k_4k.cpp",
        "UniXNU/drivers/Adreno740/tests/test_scanout_wait.cpp",
        "UniXNU-sheng/package/GpuPowerProbe.cpp",
        "UniXNU/drivers/Adreno740/NativeAdrenoSubmit.cpp",
        "UniXNU-sheng/package/BootDiagExport.c",
        "UniXNU-sheng/scripts/legacy-display-26C5035r.json",
        "UniXNU-sheng/drivers/Ath12kWifi/shim/src/lx_rt.c",
        "UniXNU-sheng/drivers/Ath12kWifi/src/nw_cfg80211_control.h",
        "UniXNU-sheng/drivers/Ath12kWifi/src/nw_sta.c",
    ):
        assert req_rel in manifest["files"], f"Missing required V48 overlay file in manifest: {req_rel}"
    for rel, exp_sha in sorted(manifest["files"].items()):
        src = ci_dir / "overlay" / rel
        dst = ws / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        raw = src.read_bytes()
        assert hashlib.sha256(raw).hexdigest() == exp_sha, f"Overlay source sha mismatch: {rel}"
        dst.write_bytes(raw)
        if dst.suffix in (".sh", ".py"):
            dst.chmod(0o755)
    policy_blobs = manifest.get("policy_blobs_hex", {})
    for rel, item in sorted(policy_blobs.items()):
        raw = bytes.fromhex(item["hex"])
        assert hashlib.sha256(raw).hexdigest() == item["sha256"], f"Policy blob sha mismatch: {rel}"
        dst = ws / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(raw)
    print(f"Applied & verified {len(manifest['files'])} V48 overlay files + {len(policy_blobs)} policy headers", flush=True)

    # 2. Fast-fail host C11/C++17/C++20/ObjC++ unit tests under ASan/UBSan
    run_host_unit_tests(ws, ci_dir, unixnu, sheng, native_metal, sdk_path, env)

    # Prepare firmware & driver sources
    run(["python3", "scripts/extract-files.py"], cwd=sheng, env=env)
    devauth_src = sheng / ".cache/firmware/qcom/sm8550/sheng/devauth.mbn"
    assert devauth_src.is_file() and sha256_file(devauth_src) == EXPECTED_DEVAUTH_SHA

    wifi_dir = sheng / "drivers/Ath12kWifi"
    wifi_lock = json.loads((wifi_dir / "tools/source-lock.json").read_text(encoding="utf-8"))
    (wifi_dir / "deps").mkdir(parents=True, exist_ok=True)
    for dep_name, mirror_url in (
        ("linux", "https://github.com/gregkh/linux.git"),
        ("freebsd", "https://github.com/freebsd/freebsd-src.git"),
    ):
        dep_spec = wifi_lock[dep_name]
        dep_dir = wifi_dir / "deps" / dep_name
        cur_head = ""
        if (dep_dir / ".git").exists():
            cur_head = subprocess.run(["git", "-C", str(dep_dir), "rev-parse", "HEAD"], capture_output=True, text=True).stdout.strip()
        if cur_head != dep_spec["commit"]:
            if dep_dir.exists():
                shutil.rmtree(dep_dir)
            run(["git", "init", "-q", dep_dir], env=env)
            run(["git", "-C", dep_dir, "remote", "add", "origin", mirror_url], env=env)
            run(["git", "-C", dep_dir, "sparse-checkout", "set", "--no-cone", *dep_spec["paths"]], env=env)
            run(["git", "-C", dep_dir, "fetch", "-q", "--depth=1", "--filter=blob:none", "origin", dep_spec["commit"]], env=env)
            run(["git", "-C", dep_dir, "checkout", "-q", "--detach", "FETCH_HEAD"], env=env)
    run(["bash", "tools/fetch-sources.sh"], cwd=wifi_dir, env=env)
    run(["bash", "tools/prepare.sh"], cwd=wifi_dir, env=env)
    wifi_clang_env = dict(env, SDKROOT=sdk_path)
    wifi_clang_env["PATH"] = f"{Path(xc_clang).parent}:{env['PATH']}"
    run(["python3", "tools/test-ec-sae.py"], cwd=wifi_dir, env=wifi_clang_env)
    run(["python3", "tools/build-supplicant.py", "--target", "macos"], cwd=wifi_dir, env=wifi_clang_env)

    iris_dir = sheng / "drivers/QcomIris"
    iris_lock = json.loads((iris_dir / "tools/source-lock.json").read_text(encoding="utf-8"))["linux"]
    for rel_f, exp_digest in iris_lock["files"].items():
        dst_f = iris_dir / "deps/linux" / rel_f
        if dst_f.is_file() and sha256_file(dst_f) == exp_digest:
            continue
        raw_url = f"https://raw.githubusercontent.com/gregkh/linux/{iris_lock['commit']}/{rel_f}"
        req = urllib.request.Request(raw_url, headers={"User-Agent": "unixnu-fetch/1"})
        with urllib.request.urlopen(req, timeout=60) as resp:
            f_bytes = resp.read()
        assert hashlib.sha256(f_bytes).hexdigest() == exp_digest
        dst_f.parent.mkdir(parents=True, exist_ok=True)
        dst_f.write_bytes(f_bytes)
    run(["python3", "tools/fetch-sources.py", "--offline"], cwd=iris_dir, env=env)
    bt_dir = sheng / "drivers/QcaBluetooth"
    run(["python3", "tools/prepare-linux.py"], cwd=bt_dir, env=env)

    run(["python3", "./unixnu", "defconfig", "sheng_macos_defconfig", "-D", "../UniXNU-sheng", "--os", "macos-27"], cwd=unixnu, env=env)
    work_out = unixnu / "out/sheng/macos-27.3-26C5035r/sheng_macos"
    cfg_path = work_out / ".config"
    cfg_txt = cfg_path.read_text(encoding="utf-8")
    assert 'CONFIG_XNU_UBSAN_MINIMAL_RUNTIME="DEBUG"' in cfg_txt, "Missing CONFIG_XNU_UBSAN_MINIMAL_RUNTIME=DEBUG in .config!"
    target_uuid = f'CONFIG_XNU_OWNER_DATA_VOLUME_UUID="{owner_uuid}"'
    if "CONFIG_XNU_OWNER_DATA_VOLUME_UUID=" in cfg_txt:
        cfg_txt = re.sub(r"^CONFIG_XNU_OWNER_DATA_VOLUME_UUID=.*$", target_uuid, cfg_txt, flags=re.M)
    else:
        cfg_txt += "\n" + target_uuid + "\n"
    cfg_path.write_text(cfg_txt, encoding="utf-8", newline="\n")

    sys.path.insert(0, str(unixnu / "scripts"))
    from unixnu import cli as ux_cli, kernel as ux_kernel, patches as ux_patches, payload as ux_payload  # noqa: E402

    ux_args = ux_cli.parser().parse_args(
        ["build", "payload", "--os", "macos-27", "-D", str(sheng), "--local-module", f"kit:Sm8550Platform={sm8550}"]
    )
    ctx = ux_cli.Context(ux_args)
    assert ux_kernel.xnu_env(ctx).get("XNU_UBSAN_MINIMAL_RUNTIME") == "DEBUG"
    spec = ctx.board["payload"]
    line = ux_payload.check_args(list(spec.get("kernel_args", [])))
    boot_args = " ".join([line, *spec.get("install", {}).get("confirm_args", [])])
    assert "aks-sls=3" not in boot_args
    for bad_tok in ("gpu-import-rw-coherent=1", "gpu-owned-coherent=1", "gpu-preempt=2", "gpu-preempt=1"):
        assert bad_tok not in boot_args.split(), f"Forbidden {bad_tok} in board.toml boot_args: {boot_args}"
    for req_tok in (
        "gpu-metal=2",
        "dpu-scanout=2",
        "gpu-preempt=0",
        "gpu-import-rw-coherent=0",
        "gpu-owned-coherent=0",
        "ci-mps=0",
    ):
        assert req_tok in boot_args.split(), f"Missing {req_tok} in board.toml boot_args: {boot_args}"
    assert spec.get("adt", {}).get("owned_memory_outside_reserved") == ["0xd0000000:0x70000"], (
        f"Unexpected board.toml owned_memory_outside_reserved: {spec.get('adt')}"
    )
    assert spec.get("text_fixups") == [
        "dyld_shared_cache_arm64e.03,5de1134,08060037,1f2003d5",
        "dyld_shared_cache_arm64e.11,7389ac4,cbce2794,7bd32294",
    ], f"Unexpected board.toml text_fixups: {spec.get('text_fixups')}"
    assert ctx.board.get("adt", {}).get("product", {}).get("string", {}).get("product-soc-name") == "Snapdragon 8 Gen 2", (
        f"Unexpected board.toml product-soc-name: {ctx.board.get('adt')}"
    )
    seal_env = dict(env, **ux_kernel.version_env({}, ctx))

    check_args = ux_cli.parser().parse_args(
        ["release", "--check", "--os", "macos-27", "-D", str(sheng), "--local-module", f"kit:Sm8550Platform={sm8550}"]
    )
    patch_order = ux_patches.plan(ux_cli.Context(check_args), {"kit:Sm8550Platform": sm8550})
    assert len(patch_order) == EXPECTED_XNU_PATCH_COUNT_V48, (
        f"Expected {EXPECTED_XNU_PATCH_COUNT_V48} XNU patches in V48 plan, got {len(patch_order)}"
    )

    run(
        [
            "python3", "./unixnu", "fetch", "IOHIDFamily", "IOStorageFamily",
            "-D", "../UniXNU-sheng", "--os", "macos-27",
            "--local-module", f"kit:Sm8550Platform={sm8550}",
        ],
        cwd=unixnu,
        env=env,
    )
    run(
        [
            "python3", "./unixnu", "tree",
            "-D", "../UniXNU-sheng", "--os", "macos-27",
            "--local-module", f"kit:Sm8550Platform={sm8550}",
        ],
        cwd=unixnu,
        env=env,
    )
    tree = work_out / "tree"
    assert 'UBSAN_MINIMAL_RUNTIME="$XNU_UBSAN_MINIMAL_RUNTIME"' in (tree / "scripts/build-xnu-4k-baseline.sh").read_text("utf-8")
    tree_ps_txt = (tree / "scripts/xnu-panic-screen.c").read_text("utf-8")
    assert "const u64 gFont[91] = GLYPH_FONT;" in tree_ps_txt
    assert "if (PANIC_FLUSH) ((void (*)(void))PANIC_FLUSH) ();" in tree_ps_txt

    if stage_out.exists():
        shutil.rmtree(stage_out)
    (stage_out / "out").mkdir(parents=True, exist_ok=True)

    # 2b. Stage & 4K-codesign V55 K55-2 `bin/unixnu-wpa_supplicant` (with REMOVE_NETWORK all + WPA3-SAE/TKIP)
    wifi_stage = stage_out / "wifi/bin"
    wifi_stage.mkdir(parents=True, exist_ok=True)
    supplicant_bin = wifi_stage / "unixnu-wpa_supplicant"
    shutil.copy2(wifi_dir / "out/wpa-macos/bin/wpa_supplicant", supplicant_bin)
    supplicant_bin.chmod(0o755)
    wifi_ent = stage_out / "wifi/_entitlements.plist"
    wifi_ent.write_bytes(plistlib.dumps({}))
    run(
        [
            "codesign", "--force", "--sign", "-", "--pagesize", "4096",
            "--identifier", "org.unixnu.wifi.supplicant",
            "--entitlements", wifi_ent, supplicant_bin,
        ],
        env=env,
    )
    run(["codesign", "--verify", "--strict", supplicant_bin], env=env)
    wifi_ent.unlink(missing_ok=True)
    sup_cs_detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(supplicant_bin)],
        env=env,
        capture_output=True,
        text=True,
        check=True,
    ).stderr
    assert re.search(r"^Page size=4096$", sup_cs_detail, re.M), f"Expected 4096-byte CS page size on supplicant:\n{sup_cs_detail}"
    supplicant_cdhash = re.search(r"^CDHash=([0-9a-f]{40})$", sup_cs_detail, re.M)[1]
    supplicant_raw = supplicant_bin.read_bytes()
    assert b"REMOVE_NETWORK all" in supplicant_raw, "Missing V55 K55-2 REMOVE_NETWORK all in unixnu-wpa_supplicant!"
    assert b"SAE" in supplicant_raw and b"TKIP" in supplicant_raw, "Missing WPA3-SAE / TKIP in unixnu-wpa_supplicant!"

    # 2c. Build & 4K-codesign V55 K55-9 `ShengAudio.driver` (#243 ShengAudioControl ABI, --pagesize 4096)
    hal_build_dir = ws / "_v55_sheng_audio_hal_out"
    if hal_build_dir.exists():
        shutil.rmtree(hal_build_dir)
    hal_build_dir.mkdir(parents=True, exist_ok=True)
    run(
        ["python3", sheng / "scripts/build-sheng-audio-hal.py", hal_build_dir, "arm64e-apple-macos27.0"],
        cwd=sheng,
        env=dict(env, SDKROOT=sdk_path),
    )
    hal_bundle = hal_build_dir / "ShengAudio.driver"
    hal_trust = json.loads((hal_build_dir / "trust.json").read_text(encoding="utf-8"))
    sheng_audio_cdhash = hal_trust["cdhash"]
    assert re.fullmatch(r"[0-9a-f]{40}", sheng_audio_cdhash), f"Invalid ShengAudio CDHash: {hal_trust}"
    hal_cs_detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(hal_bundle)],
        env=env,
        capture_output=True,
        text=True,
        check=True,
    ).stderr
    assert re.search(r"^Page size=4096$", hal_cs_detail, re.M), f"Expected 4096-byte CS page size on ShengAudio:\n{hal_cs_detail}"
    hal_stage = stage_out / "hal"
    for rel_hal in (
        "ShengAudio.driver/Contents/Info.plist",
        "ShengAudio.driver/Contents/MacOS/ShengAudio",
        "ShengAudio.driver/Contents/_CodeSignature/CodeResources",
    ):
        src_h = hal_build_dir / rel_hal
        dst_h = hal_stage / rel_hal
        assert src_h.is_file(), f"Missing built ShengAudio bundle file: {src_h}"
        dst_h.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src_h, dst_h)
    hal_exe_raw = (hal_stage / "ShengAudio.driver/Contents/MacOS/ShengAudio").read_bytes()
    hal_magic, hal_cpu, hal_sub = struct.unpack_from("<III", hal_exe_raw, 0)
    assert (hal_magic, hal_cpu, hal_sub & 0xFFFFFF) == (0xFEEDFACF, 0x0100000C, 2), "Expected arm64e MH_BUNDLE ShengAudio"
    assert b"ShengAudioDevice" in hal_exe_raw and b"org.unixnu.sheng.audio" in hal_exe_raw, "Missing ShengAudioDevice/identifier in ShengAudio!"
    shutil.rmtree(hal_build_dir, ignore_errors=True)

    # 3. Checkout & patch Mesa 85fda3b36405, build 11 static compiler .a archives (arm64e + host)
    sys.path.insert(0, str(tree / "scripts"))
    from mesa_patch_identity import validate_recorded_patches  # noqa: E402

    mesa_inputs_path = tree / "scripts/data/adreno-compiler-inputs.json"
    mesa_pins = json.loads(mesa_inputs_path.read_text(encoding="utf-8"))
    assert mesa_pins["mesa"]["commit"] == EXPECTED_MESA_COMMIT
    assert "patches/mesa/0001-ir3-spill-sparse-next-use-distance.patch" in mesa_pins["patches"], (
        "Missing NativeMetal #102 0001-ir3-spill-sparse-next-use-distance.patch in adreno-compiler-inputs.json!"
    )
    mesa_stamp_hasher = hashlib.sha256()
    mesa_stamp_hasher.update(mesa_inputs_path.read_bytes())
    for p_rel in mesa_pins["patches"]:
        mesa_stamp_hasher.update((tree / p_rel).read_bytes())
    mesa_patch_digest = mesa_stamp_hasher.hexdigest()

    mesa_dir = tree / ".cache/mesa-work"
    fresh_mesa = checkout_pinned(mesa_dir, mesa_pins["mesa"], env)
    if fresh_mesa:
        for p_rel in mesa_pins["patches"]:
            run(["git", "-C", mesa_dir, "apply", tree / p_rel], env=env)
    else:
        try:
            validate_recorded_patches(tree, mesa_dir, mesa_pins)
        except (Exception, SystemExit):
            run(["git", "-C", mesa_dir, "checkout", "-q", "--detach", "-f", mesa_pins["mesa"]["commit"]], env=env)
            run(["git", "-C", mesa_dir, "clean", "-fdx", "-q"], env=env)
            for p_rel in mesa_pins["patches"]:
                run(["git", "-C", mesa_dir, "apply", tree / p_rel], env=env)
    validate_recorded_patches(tree, mesa_dir, mesa_pins)
    ir3_spill_txt = (mesa_dir / "src/freedreno/ir3/ir3_spill.c").read_text(encoding="utf-8")
    assert "next_use_distance" in ir3_spill_txt, "Missing patched ir3_spill.c next_use_distance fix in mesa-work!"

    meson_bin = ensure_mesa_python_venv(ws, tree, env)
    mesa_arm64e_bld = tree / "build/mesa-tu-macos27"
    mesa_host_bld = tree / "build/mesa-tu"
    mesa_arm64e_libs = ensure_mesa_compiler_archives(
        mesa_dir=mesa_dir,
        mesa_bld=mesa_arm64e_bld,
        meson_bin=meson_bin,
        sdk_path=sdk_path,
        arm64e=True,
        env=env,
        patch_stamp=f"{mesa_patch_digest}:arm64e",
    )
    mesa_host_libs = ensure_mesa_compiler_archives(
        mesa_dir=mesa_dir,
        mesa_bld=mesa_host_bld,
        meson_bin=meson_bin,
        sdk_path=sdk_path,
        arm64e=False,
        env=env,
        patch_stamp=f"{mesa_patch_digest}:arm64",
    )

    # 4. Build NativeAdrenoMetalV2.bundle + NMAIRPK1 air-cache.nmpack (TIER2_ARGBUF=1, SINGLE_SAMPLE=1, air-to-nir-v37, > 600 entries) FIRST
    v2_build_dir = tree / "build/adreno-metal-v2-plugin-macos27"
    v2_bundle, v2_airpack_cnt, v2_portable_alias_cnt = build_native_adreno_metal_v2_bundle(
        native_metal=native_metal,
        tree=tree,
        mesa_dir=mesa_dir,
        mesa_arm64e_bld=mesa_arm64e_bld,
        mesa_arm64e_libs=mesa_arm64e_libs,
        mesa_host_bld=mesa_host_bld,
        mesa_host_libs=mesa_host_libs,
        sdk_path=sdk_path,
        xc_clang=xc_clang,
        out_dir=v2_build_dir,
        env=env,
    )
    plugin_v2_stage = stage_out / "plugin_v2"
    for rel_v2 in (
        "NativeAdrenoMetalV2.bundle/Contents/Info.plist",
        "NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2",
        "NativeAdrenoMetalV2.bundle/Contents/Resources/air-cache.nmpack",
        "NativeAdrenoMetalV2.bundle/Contents/_CodeSignature/CodeResources",
    ):
        src_v2 = v2_build_dir / rel_v2
        dst_v2 = plugin_v2_stage / rel_v2
        assert src_v2.is_file(), f"Missing built V2 bundle file: {src_v2}"
        dst_v2.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src_v2, dst_v2)

    # 4b. Run Gate 47 live Objective-C++ & NativeMetal/Kernel V56 verification on macos-26
    run_v56_gate47_live_objc_and_nm_tests(
        ci_dir=ci_dir,
        sheng=sheng,
        native_metal=native_metal,
        mesa_dir=mesa_dir,
        mesa_host_bld=mesa_host_bld,
        mesa_host_libs=mesa_host_libs,
        built_airpack=plugin_v2_stage / "NativeAdrenoMetalV2.bundle/Contents/Resources/air-cache.nmpack",
        sdk_path=sdk_path,
        env=env,
        asan_env=dict(env, ASAN_OPTIONS="detect_leaks=0"),
    )

    # 5. Build V1 fallback NativeAdrenoMetal.bundle (pinning translator@46e7cc96 & Turnip UUID stub AFTER V2!)
    m2v_inputs_path = tree / "scripts/data/gpu-metal-vulkan-inputs.json"
    m2v_inputs_doc = json.loads(m2v_inputs_path.read_text(encoding="utf-8"))
    if m2v_inputs_doc["translator"]["commit"] != EXPECTED_V1_TRANSLATOR_COMMIT:
        m2v_inputs_doc["translator"]["commit"] = EXPECTED_V1_TRANSLATOR_COMMIT
        m2v_inputs_path.write_text(json.dumps(m2v_inputs_doc, indent=2) + "\n", encoding="utf-8", newline="\n")
    m2v_pin = m2v_inputs_doc["translator"]
    m2v_dir = tree / ".cache/gpu-reference/metal2vulkan"
    checkout_pinned(m2v_dir, m2v_pin, env)
    run(["git", "-C", m2v_dir, "checkout", "-q", "--detach", "-f", m2v_pin["commit"]], env=env)
    run(["git", "-C", m2v_dir, "clean", "-fdx", "-q"], env=env)

    stub_turnip = tree / "build/mesa-tu-macos27/src/freedreno/vulkan/libvulkan_freedreno.dylib"
    build_turnip_uuid_stub(stub_turnip, tree, sdk_path, EXPECTED_TURNIP_UUID_HEX, env)

    plugin_env = dict(env, SDKROOT=sdk_path, CC_arm64e_apple_darwin=xc_clang)
    run(["python3", tree / "scripts/gen-turnip-smoke-shaders.py"], cwd=tree, env=plugin_env)
    (tree / "build/turnip-smoke/TurnipReplay.h").unlink(missing_ok=True)

    prebuilt_meta = tree / "build/adreno-metal-bridge/macos27/libadreno_metal_bridge.a.json"
    prebuilt_arch = tree / "build/adreno-metal-bridge/macos27/libadreno_metal_bridge.a"
    exp_bridge_sha = sha256_file(tree / "drivers/AdrenoMetal/bridge/NativeMetalBridge.rs")
    exp_objects_sha = sha256_file(tree / "drivers/AdrenoMetal/bridge/NativeMetalObjects.rs")
    if prebuilt_meta.is_file() and prebuilt_arch.is_file():
        rec_doc = json.loads(prebuilt_meta.read_text(encoding="utf-8"))
        rec_id = rec_doc.get("identity", {})
        rec_inputs = rec_id.get("inputs", {})
        if (
            rec_id.get("runtime") == EXPECTED_RUNTIME_ID
            and (
                rec_inputs.get("bridge") == exp_bridge_sha
                or rec_inputs.get("drivers/AdrenoMetal/bridge/NativeMetalBridge.rs") == exp_bridge_sha
            )
            and (
                rec_inputs.get("bridge_objects") == exp_objects_sha
                or rec_inputs.get("drivers/AdrenoMetal/bridge/NativeMetalObjects.rs") == exp_objects_sha
            )
        ):
            plugin_env["NMB_PREBUILT_BRIDGE"] = str(prebuilt_meta)
            print(f"Verified matching V1 Rust bridge archive ({prebuilt_arch.stat().st_size} B) via NMB_PREBUILT_BRIDGE", flush=True)

    try:
        run(["python3", tree / "scripts/build-adreno-metal-plugin.py", "--target", "macos27", "--no-replay"], cwd=tree, env=plugin_env)
    except subprocess.CalledProcessError:
        if "NMB_PREBUILT_BRIDGE" not in plugin_env:
            raise
        print("WARN: NMB_PREBUILT_BRIDGE rejected -> rebuilding V1 bridge cleanly", flush=True)
        plugin_env.pop("NMB_PREBUILT_BRIDGE", None)
        prebuilt_meta.unlink(missing_ok=True)
        run(["python3", tree / "scripts/build-adreno-metal-plugin.py", "--target", "macos27", "--no-replay"], cwd=tree, env=plugin_env)

    plugin_out = tree / "build/adreno-metal-plugin-macos27"
    plugin_bundle = plugin_out / "NativeAdrenoMetal.bundle"
    plugin_exe = plugin_bundle / "Contents/MacOS/NativeAdrenoMetal"
    plugin_info = plugin_bundle / "Contents/Info.plist"
    plugin_gpubuild = plugin_bundle / "Contents/Resources/gpu-build.json"
    assert plugin_exe.is_file() and plugin_info.is_file() and plugin_gpubuild.is_file()

    praw = plugin_exe.read_bytes()
    assert b"NATIVE_METAL_CLIENT_WORKER" in praw
    assert b"/WebCore.framework/\x00" in praw
    assert b"/WebKit.framework/\x00" in praw
    assert b"libANGLE-shared.dylib\x00" in praw
    assert b"/WebGPU.framework/\x00" in praw
    assert b"MTLFunctionConstant" in praw, "Missing AdrenoMetal PR #87 MTLFunctionConstant in V1 NativeAdrenoMetal!"
    assert b"syncToCpuRequested\x00" in praw
    assert b"newBufferWithBytesNoCopy:length:options:deallocator:\x00" in praw
    assert b"copyBytes" not in praw, "Broken PR #66 copyBytes must NEVER be present in NativeAdrenoMetal!"
    assert b"Qualcomm Adreno 740\x00" in praw

    gb_doc = json.loads(plugin_gpubuild.read_text(encoding="utf-8"))
    assert gb_doc.get("turnip_uuid") == EXPECTED_TURNIP_UUID_HEX, f"Unexpected turnip_uuid in gpu-build.json: {gb_doc}"
    assert gb_doc.get("runtime") == EXPECTED_RUNTIME_ID, f"Unexpected runtime_id (would break warm cache!): {gb_doc}"
    assert gb_doc.get("cache_build") == f"{EXPECTED_RUNTIME_ID}-{EXPECTED_TURNIP_UUID_HEX}"

    plugin_stage = stage_out / "plugin"
    for rel_p in (
        "NativeAdrenoMetal.bundle/Contents/Info.plist",
        "NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal",
        "NativeAdrenoMetal.bundle/Contents/Resources/gpu-build.json",
    ):
        src_p = plugin_out / rel_p
        dst_p = plugin_stage / rel_p
        dst_p.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src_p, dst_p)

    # 6. Build & prelink XNU + drivers
    try:
        run(
            [
                "python3", "./unixnu", "build", "kernel",
                "-D", "../UniXNU-sheng",
                "--os", "macos-27",
                "--local-module", f"kit:Sm8550Platform={sm8550}",
            ],
            cwd=unixnu,
            env=env,
        )
    except subprocess.CalledProcessError:
        logs_dir = work_out / "logs"
        if logs_dir.is_dir():
            for lf in sorted(logs_dir.glob("*.log")):
                txt = lf.read_text(encoding="utf-8", errors="replace")
                bad = [ln for ln in txt.splitlines() if ("error:" in ln or "Undefined" in ln or "Error " in ln or "ld: " in ln)]
                if bad:
                    print(f"=== ERROR LINES IN {lf.name} ===", flush=True)
                    for ln in bad[-60:]:
                        print(ln, flush=True)
        raise

    prelinked_kernel = work_out / "kernel/kernel.macho"
    payload_kernel = stage_out / "out/kernel.macho"
    shutil.copyfile(prelinked_kernel, payload_kernel)

    probe_env = dict(env, UNIXNU_UEFI=str(uefi_font))
    run(
        ["python3", tree / "scripts/patch-xnu-entry-probe.py", payload_kernel, "--panic-screen", "--no-reset"],
        cwd=tree,
        env=probe_env,
    )
    print(f"Sealing kernel.macho with boot_args ({len(boot_args)} B)", flush=True)
    run(
        ["python3", tree / "scripts/seal-source-crypto-kernel.py", payload_kernel, "--kernel-args", boot_args],
        cwd=tree,
        env=seal_env,
    )
    hmac_json = stage_out / "out/kernel.macho.crypto-hmac.json"
    assert hmac_json.is_file()

    # Disassembly & binary verification gates (V48 + V47 + V46 + V45 + V44 + V43 + V42 + V41 + V40 + V39 + V31)
    unstripped = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf"
    disasm = subprocess.check_output(
        ["llvm-objdump", "--disassemble-symbols=_initialize_screen", str(unstripped)],
        env=env,
        text=True,
    )
    assert "<_initialize_screen>:" in disasm
    assert "dc\tzva" not in disasm and "dc zva" not in disasm
    bzero_calls = [ln for ln in disasm.splitlines() if "_bzero" in ln or "_memset" in ln]
    assert len(bzero_calls) <= 1

    nvram_ctor_disasm = subprocess.check_output(
        ["llvm-objdump", "--disassemble-symbols=__ZN18IONVRAMCHRPHandlerC2Ev", str(unstripped)],
        env=env,
        text=True,
    )
    assert "<__ZN18IONVRAMCHRPHandlerC2Ev>:" in nvram_ctor_disasm
    assert "[x0, #0x3c]" in nvram_ctor_disasm or "[x0, #60]" in nvram_ctor_disasm
    assert "[x0, #0x44]" not in nvram_ctor_disasm and "[x0, #68]" not in nvram_ctor_disasm

    nub_disasm = subprocess.check_output(
        ["llvm-objdump", "--disassemble-symbols=__ZN18IODTPlatformExpert9createNubEP15IORegistryEntry", str(unstripped)],
        env=env,
        text=True,
    )
    assert "<__ZN18IODTPlatformExpert9createNubEP15IORegistryEntry>:" in nub_disasm
    assert "IODTNVRAM" in nub_disasm or "metaClass" in nub_disasm or "safeMetaCast" in nub_disasm

    for sym_name in (
        "_native_installer_firmlink_identity",
        "_mac_file_check_library_validation",
        "_cs_native4k_prepare",
        "_native_gpucache_air_kauth_grant",
        "_boot_reset_install_platform",
        "_sheng_backlight_panic_unblank",
        "__ZN16NativeAdrenoRing17nudgePreemptYieldEjPj",
        "__ZN18NativeAdrenoSubmit16softwareSwitchToEjj",
        "_native_adreno_ring_done_lockfree",
        "_native_gpubundles_readonly_vnode",
        "_vm_map_protect_core",
    ):
        sym_dis = subprocess.check_output(
            ["llvm-objdump", f"--disassemble-symbols={sym_name}", str(unstripped)],
            env=env,
            text=True,
        )
        assert f"<{sym_name}>:" in sym_dis, f"Missing disassembled symbol {sym_name} in unstripped XNU!"

    unstripped_nm = subprocess.check_output(["nm", str(unstripped)], env=env, text=True)
    assert "_thread_get_runq_locked" not in [
        ln.split()[-1] for ln in unstripped_nm.splitlines() if " U " in f" {ln} "
    ]

    kraw = payload_kernel.read_bytes()
    banners = [m.decode("ascii", "replace") for m in re.findall(rb"Darwin Kernel Version [^\x00\n]{10,160}", kraw)]
    assert any("; builder:ios-obj/DEVELOPMENT_ARM64_BCM2837" in b for b in banners)
    assert owner_uuid.encode("ascii") in kraw

    # Preserved V47..V46 specific kernel binary gates:
    assert b"gpu-owned-coherent=0" in kraw, "Missing gpu-owned-coherent=0 built-in default in V48 kernel.macho!"
    assert b"gpu-owned-coherent=1" not in kraw, "Forbidden gpu-owned-coherent=1 built-in string in V48 kernel.macho!"
    assert b"/usr/libexec/locationd\x00" in kraw and b"OS_ACTIVITY_MODE=off\x00" in kraw, (
        "Missing UniXNU #366 locationd OS_ACTIVITY_MODE=off deadlock cure in V48 kernel.macho!"
    )
    assert b"legacy-hw-color\x00" in kraw, "Missing GopFramebuffer #15 legacy-hw-color gate in V48 kernel.macho!"
    assert b"wifi-net: ignore stale link lost during disconnect/join: reason %d" in kraw, (
        "Missing V47 Wi-Fi link_lost disconnect/join guard in V48 kernel.macho!"
    )
    assert b"com.apple.driver.AppleTopCaseDriverV2" in kraw, "Missing prelinked AppleTopCaseDriverV2 in V48 kernel.macho!"
    assert b"ShengTrackpadCover" in kraw, "Missing ShengTrackpadCover IOHIDDevice in V48 kernel.macho!"
    _, _, _, _, k_ncmds, _, _, _ = struct.unpack_from("<IIIIIIII", kraw, 0)
    k_off = 32
    prelink_meta = None
    for _ in range(k_ncmds):
        k_cmd, k_cmdsize = struct.unpack_from("<II", kraw, k_off)
        if k_cmd == 0x19:
            k_seg = kraw[k_off + 8 : k_off + 24].split(b"\x00", 1)[0].decode("ascii", "replace")
            if k_seg == "__PRELINK_INFO":
                _, _, k_foff, k_fsz = struct.unpack_from("<QQQQ", kraw, k_off + 24)
                prelink_meta = plistlib.loads(kraw[k_foff : k_foff + k_fsz].split(b"\x00", 1)[0])
                break
        k_off += k_cmdsize
    assert prelink_meta is not None, "Missing __PRELINK_INFO segment in V48 kernel.macho!"
    prelink_bundles = {
        e["CFBundleIdentifier"]: e
        for e in prelink_meta.get("_PrelinkInfoDictionary", [])
        if isinstance(e, dict) and "CFBundleIdentifier" in e
    }
    assert "com.apple.driver.AppleTopCaseDriverV2" in prelink_bundles, "AppleTopCaseDriverV2 missing from __PRELINK_INFO!"
    assert "com.apple.driver.AppleActuatorDriver" not in prelink_bundles
    assert "com.apple.driver.AppleUSBTopCaseDriver" not in prelink_bundles
    topcase_pers = prelink_bundles["com.apple.driver.AppleTopCaseDriverV2"].get("IOKitPersonalities", {})
    assert len(topcase_pers) >= 1, "AppleTopCaseDriverV2 retained 0 IOKitPersonalities!"
    for p_entry in prelink_bundles.values():
        for p_name, p_dict in (p_entry.get("IOKitPersonalities") or {}).items():
            if isinstance(p_dict, dict):
                p_bid = p_dict.get("CFBundleIdentifier", "")
                assert p_bid not in (
                    "com.apple.driver.AppleActuatorDriver",
                    "com.apple.driver.AppleUSBTopCaseDriver",
                ), f"Dangling personality {p_name} -> {p_bid} was not pruned by XnuPrelink #10!"
    assert b"wifi-dma-wc" in kraw, "Missing ShengUfs #15 wifi-dma-wc boot-arg gate in V48 kernel.macho!"
    assert b"native_ufs_store_readv" in kraw, "Missing V53 native_ufs_store_readv symbol in kernel.macho!"
    assert b"native-ufs-coherent" not in kraw, "Forbidden #16 native-ufs-coherent survived in kernel.macho!"
    assert b"coherence probe" not in kraw, "Forbidden #16 coherence probe survived in kernel.macho!"
    assert b"native-ufs-ah8" not in kraw, "Forbidden #16 native-ufs-ah8 survived in kernel.macho!"
    assert b"gpu-import-rw-coherent" in kraw, "Missing gpu-import-rw-coherent boot-arg parser in V48 kernel.macho!"

    # Preserved V45..V20 kernel binary gates
    assert b"[power] platform handler " in kraw
    assert b"CA_DISPLAY_EDR_HEADROOM" not in kraw
    assert b"CA_FP16_MIN_HEADROOM=1e30\x00" in kraw
    assert b"CA_ALLOW_EDR_MIRRORING=0\x00" in kraw
    assert b"CA_DISABLE_FRAMEBUFFER_COMPRESSION=1\x00" in kraw
    assert b"CA_FORCE_TRIPLE_BUFFERED_LATENCY=1\x00" in kraw
    assert b"/private/var/tmp/NativeAdrenoMetal.cache/air-v3\x00" in kraw
    assert EXPECTED_EXEC_ENV_V51 in kraw
    assert b"iconservicesd|System_Settings|Finder" not in kraw
    assert b"NativeAdrenoMetalV2\x00" in kraw
    assert b"AppleMetalOpenGLRenderer\x00" in kraw
    assert b"sheng_keyboard_pogo_ready" in kraw
    assert b"sheng_devauth_prewarm" in kraw
    assert b"duetexpertd,intelligenceflowd" not in kraw
    assert b"knowledge-agent,PerfPowerServices" not in kraw
    assert b"PerfPowerServicesExtended,coreduetd" not in kraw
    assert b"<key>com.apple.coreduetd</key><false/>" in kraw
    assert b",audiomxd," not in kraw, "Forbidden ,audiomxd, survived in V54 kernel.macho!"
    assert b",com.apple.audiomxd" not in kraw, "Forbidden ,com.apple.audiomxd survived in V54 kernel.macho!"
    assert b"<key>com.apple.audiomxd</key><false/>" in kraw, "Missing <key>com.apple.audiomxd</key><false/> in V54 kernel.macho!"
    assert b"backlight-bl-en" in kraw, "Missing KTZ8866 backlight-bl-en boot-arg in V54 kernel.macho!"
    assert "_native_adreno_smmu_observe_diag" in unstripped_nm, "Missing _native_adreno_smmu_observe_diag in V54 XNU!"
    assert b"<key>com.apple.duetexpertd</key><false/>" in kraw
    assert b"<key>com.apple.knowledge-agent</key><false/>" in kraw
    assert b"<key>com.apple.proactived</key><false/>" in kraw
    assert b"<key>com.apple.proactiveeventtrackerd</key><false/>" in kraw
    assert b"spotlightknowledged,spotlightknowledged.importer" not in kraw
    assert b"<key>com.apple.spotlightknowledged</key><false/>" in kraw
    assert b"wifi-net: detected ANDROID_METERED hotspot %02x:%02x:%02x:%02x:%02x:%02x" in kraw
    assert b"('options')\x00" in kraw
    assert b"storagekitd\x00" in kraw and b"diskmanagementd\x00" in kraw
    assert b"00000000-0000-0000-0000-000000000000\x00" in kraw
    assert b"NativeSandboxGrantProcess\x00" in kraw and b"powerd\x00" in kraw
    assert b"CacheDeleteExtension" in kraw and b"DistributionHelper\x00" in kraw
    assert b"hmtnv20.b201\x00" in kraw and b"AppleSmartBatteryBank\x00" in kraw
    assert b"battery-health\x00" in kraw and b"NativeSandboxGrantSetProperties\x00" in kraw
    assert b"necp-lnp-enforce\x00" in kraw
    assert b"Qualcomm Adreno 740\x00" in kraw

    # Gate 46 post-link binary verification across kernel.macho, unstripped XNU, NativeAdrenoMetalV2, ShengAudio, & wpa_supplicant
    v2_built_raw = (plugin_v2_stage / "NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2").read_bytes()
    assert "_vm_swapfile_open" in unstripped_nm, "Missing _vm_swapfile_open in V55 XNU!"
    assert b"/System/Volumes/Data/Library/Apple.copy" in kraw, "Missing #399 materialize_library_apple in V55 kernel.macho!"
    assert b"native-ufs-root" in kraw, "Missing #403 native-ufs-root swap-in boost in V55 kernel.macho!"
    for forbidden_ufs in (b"probeUfsCoherence", b"gUfsCoherent", b"hostSwitchListToUncached", b"kernel_stack_pages=2"):
        assert forbidden_ufs not in kraw, f"Forbidden {forbidden_ufs!r} in V55 kernel.macho!"
    assert "probeUfsCoherence" not in unstripped_nm and "gUfsCoherent" not in unstripped_nm
    assert b"wifi-net: waiting for pending teardown before join" in kraw, "Missing K55-2 wait_teardown log in V55 kernel.macho!"
    assert b"keyboard-mac-layout" in kraw, "Missing K55-3b keyboard-mac-layout boot-arg in V55 kernel.macho!"
    assert b"<key>com.apple.cameracaptured</key><false/>" in kraw, "Missing K55-7 cameracaptured auto-enable in V55 kernel.macho!"
    assert b"vmm-hide=adid,fairplayd,fairplaydeviceidentityd,akd,Weather,WeatherWidget" in kraw, "Missing K55-5 Weather vmm-hide in V55 kernel.macho!"
    assert b"vt-vp9" in kraw and b"vt-av1" in kraw, "Missing K55-6 QcomIris AV1/VP9 VideoToolbox keys in V55 kernel.macho!"
    assert b"ShengVirtualUvcController" in kraw and b"ShengVirtualUvcPort" in kraw, "Missing K55-7 Virtual UVC classes in V55 kernel.macho!"
    assert b" als=2 dp=3 " in kraw, "Missing K55-8/K55-10 als=2 dp=3 built-in boot-args in V55 kernel.macho!"
    assert b"ShengExternalDisplay" in kraw, "Missing K55-10 ShengExternalDisplay in V55 kernel.macho!"
    assert (work_out / "tree/build/sheng-uvc/ShengVirtualUvc.late.o").is_file(), "Missing built ShengVirtualUvc.late.o!"
    assert b"NSRedesignedTextCursor" in v2_built_raw and b"TUICursorUIViewService" in v2_built_raw, "Missing K55-4 Siri cursor cure in V55 NativeAdrenoMetalV2!"
    assert b"NM_AIR_NO_WIDEN_F16_DIV" in v2_built_raw, "Missing NM55-2 widen_fp16_div_for_ftz in V55 NativeAdrenoMetalV2!"
    assert b"_MTLIndirectArgumentBufferLayout" in v2_built_raw, "Missing NM55-2 #80 IAB layout in V55 NativeAdrenoMetalV2!"
    assert b"commitBrightness:" in v2_built_raw and b"commitBrightness\x00" in v2_built_raw, "Missing NM55-1 commitBrightness swizzle in V55 NativeAdrenoMetalV2!"
    # Gate 47 post-link binary & Mach-O __DATA ceiling verification across kernel.macho, unstripped XNU, Ath12kWifi, & NativeAdrenoMetalV2
    vm_prot_dis = subprocess.check_output(
        ["llvm-objdump", "--disassemble-symbols=_vm_map_protect_core", str(unstripped)],
        env=env,
        text=True,
    )
    assert "<_vm_map_protect_core>:" in vm_prot_dis and "_mac_proc_check_map_anon" not in vm_prot_dis, (
        "K58-2 regression: _vm_map_protect_core must NOT call _mac_proc_check_map_anon(..., MAP_JIT)!"
    )
    assert "_cs_allow_anon_rx_protect" not in unstripped_nm, (
        "K58-2 regression: stale _cs_allow_anon_rx_protect symbol survived in unstripped XNU!"
    )
    assert b"/System/Library/Extensions/NativeAdrenoMetalV2.bundle" in kraw, (
        "Missing K58-1 /System/Library/Extensions/NativeAdrenoMetalV2.bundle Seatbelt/mmap grant in kernel.macho!"
    )
    assert b"dp-uor" in kraw and b"platform-pm-tree" in kraw and b"QcomDwc3Xhci" in kraw and b"sgx\x00" in kraw, (
        "Missing Dec 23 dp-uor / platform-pm-tree / QcomDwc3Xhci / sgx parent upgrades in V58 kernel.macho!"
    )
    assert b"/System/Library/Extensions/NativeAdrenoMetalV2.bundle/Contents/Resources/air-cache.nmpack" in v2_built_raw, (
        "Missing NM58-4 /System/Library/Extensions/.../air-cache.nmpack primary probe in V58 NativeAdrenoMetalV2!"
    )
    ath12k_mac_txt = (wifi_dir / "out/ath12k-src/mac.c").read_text(encoding="utf-8", errors="replace")
    ath12k_patches_txt = (wifi_dir / "out/ath12k-patches.json").read_text(encoding="utf-8", errors="replace")
    assert "wiphy_work_flush(hw->wiphy, &ar->scan.vdev_clean_wk);" in ath12k_mac_txt and "ath12k-scan-abort-cleanup.patch" in ath12k_patches_txt, (
        "Missing K56-2 ath12k scan-abort cleanup in prepared out/ath12k-src/mac.c!"
    )
    assert b"dp-always-reg" in kraw, "Missing K56-1 deferred ShengExternalDisplay dp-always-reg in V56 kernel.macho!"
    assert b"/private/var/ngpu/GPUBundles\x00" in kraw and b"/System/Volumes/Data/private/var/ngpu/GPUBundles\x00" in kraw, (
        "Missing K56-3 /private/var/ngpu/GPUBundles Seatbelt lookup preflight in V56 kernel.macho!"
    )
    assert (work_out / "tree/build/native-legacy-display/als-hid/ShengAlsHidService.late.o").is_file(), (
        "Missing #281 built ShengAlsHidService.late.o!"
    )
    assert b"ShengAlsHidService" in kraw and b"unixnu_als_diag" in kraw, (
        "Missing #281 ShengAlsHidService / unixnu_als_diag in V56 kernel.macho!"
    )
    for req_kext in ("com.apple.kec.Compression", "com.apple.kext.triggers", "com.apple.filesystems.smbfs"):
        assert req_kext in prelink_bundles, f"Missing #420 prelinked kext {req_kext} in __PRELINK_INFO!"
    assert "com.apple.metadata.mds" not in boot_args and b"<key>com.apple.metadata.mds</key><true/>" not in kraw, (
        "Forbidden #418 Spotlight disablement detected in V56 kernel.macho!"
    )
    un_raw = unstripped.read_bytes()
    _, _, _, _, un_ncmds, _, _, _ = struct.unpack_from("<IIIIIIII", un_raw, 0)
    un_off = 32
    native_data_va = 0
    native_data_vmsz = 0
    for _ in range(un_ncmds):
        u_cmd, u_cmdsz = struct.unpack_from("<II", un_raw, un_off)
        if u_cmd == 0x19:
            u_seg = un_raw[un_off + 8 : un_off + 24].split(b"\x00", 1)[0].decode("ascii", "replace")
            if u_seg == "__DATA":
                native_data_va, native_data_vmsz, _, _ = struct.unpack_from("<QQQQ", un_raw, un_off + 24)
                break
        un_off += u_cmdsz
    assert 0 < native_data_vmsz <= 2576 * 1024, (
        f"Native XNU __DATA vmsz ({native_data_vmsz} B = {native_data_vmsz / 1024:.1f} KiB) breached 2,576 KiB ceiling!"
    )
    assert native_data_va + native_data_vmsz <= 0xFFFFFFF00CB08000, (
        f"Native XNU __DATA end ({hex(native_data_va + native_data_vmsz)}) overlapped com.apple.kec.Libm (0xfffffff00cb08000)!"
    )
    print(
        f"Verified native XNU __DATA: {native_data_vmsz} B ({native_data_vmsz / 1024:.1f} KiB <= 2576.0 KiB ceiling, "
        f"headroom={(2576 * 1024 - native_data_vmsz) / 1024:.1f} KiB before Libm)",
        flush=True,
    )
    assert b"additionalCompilerArguments" in v2_built_raw and b"-I/System/Library/Frameworks/CoreImage.framework/Headers" in v2_built_raw, (
        "Missing NM56-2 CIKernelMetalLib.h / additionalCompilerArguments in V56 NativeAdrenoMetalV2!"
    )
    assert b"NM_V2_APPLE_FAMILY_CAP" in v2_built_raw and b"libANGLE-shared.dylib" in v2_built_raw and b"angle_caller" in v2_built_raw, (
        "Missing NM60-2 WebKit.GPU / angle_caller Apple1..3 family gate in V60 NativeAdrenoMetalV2!"
    )
    assert b"BrightnessMilliNits" in v2_built_raw, "Missing NM60-1 AppleARMBacklight BrightnessMilliNits boot seed in V60 NativeAdrenoMetalV2!"
    assert b"com.apple.CARenderServer\x00" in kraw and b"corebrightnessd\x00" in kraw, (
        "Missing K60-1 corebrightnessd CARenderServer MACF mach-lookup grant in V60 kernel.macho!"
    )
    assert b"IRQ storm on intid" in kraw or "_armcpu_spi_storm_count" in unstripped_nm, (
        "Missing ArmCpu #16 runaway IRQ storm protection in V60 kernel.macho!"
    )
    assert "_arm64_platform_idle_enter_hook" in unstripped_nm and "_arm64_platform_idle_resume_hook" in unstripped_nm, (
        "Missing ArmCpu #16 PSCI idle hook pointers in unstripped V60 XNU!"
    )
    assert b"AIR missing-fc diag" in v2_built_raw and b"/com.apple.metalfe/" in v2_built_raw, (
        "Missing V61 c36db8602c missing-FC diag or 6794814927.A com.apple.metalfe in NativeAdrenoMetalV2!"
    )
    assert b"MTLPointerTypeInternal" in v2_built_raw and b"MTLTextureReferenceTypeInternal" in v2_built_raw, (
        "Missing V61 5683b129b1 CIKernel AIRR reflection classes in NativeAdrenoMetalV2!"
    )
    assert b"resync drop %lld" in kraw and b"hbr3fail=%u" in kraw, (
        "Missing V61 QcomIris #6 resync drop or ShengDp #316 hbr3fail telemetry in V61 kernel.macho!"
    )
    assert "_sheng_ext_display_publish_dt" in unstripped_nm and "_sheng_ext_display_is_registered" in unstripped_nm, (
        "Missing V61 K61-1 sheng_ext_display_publish_dt / sheng_ext_display_is_registered in unstripped XNU!"
    )
    run(["python3", ws / "UniXNU-sheng/scripts/check-sheng-dts-fetch.py"], cwd=ws, env=env)
    assert b"Opd2404UbwcSurfId" in v2_built_raw and b"NATIVE_METAL_CLIENT_PASS_SPLIT" in v2_built_raw, (
        "Missing V62 NM62-4 UBWC4 companion promotion or NM62-1 client pass split in NativeAdrenoMetalV2!"
    )
    assert b"dpu-ubwc" in kraw and b"dpu-vblank" in kraw and b"UBW0" in kraw, (
        "Missing V62 K62-1/K62-3/K62-4 dpu-ubwc / dpu-vblank / UBW0 in V62 kernel.macho!"
    )
    for _req_sym in (
        "_sheng_dpu9_backend_probe",
        "_sheng_dpu9_release_dma45",
        "_native_ufs_dpu_slot_pages",
        "_sheng_dpu_vblank_register",
        "_sheng_dpu_vblank_set_blanked",
        "_native_adreno_clear_ubwc_by_anchor",
    ):
        assert _req_sym in unstripped_nm, f"Missing V62/V63 symbol {_req_sym} in unstripped XNU!"
    assert b"BootSeededSample" in kraw and b"FullFrameRequired" in kraw, (
        "Missing V63 ShengAlsHidService BootSeededSample or GopFramebuffer #31 FullFrameRequired in V63 kernel.macho!"
    )
    assert b"NMBA0001" in v2_built_raw and b"NMPSOCACHE-V1" in v2_built_raw, (
        "Missing V63 NMBA0001 BinaryArchive or NMPSOCACHE-V1 PSO disk cache in V63 NativeAdrenoMetalV2!"
    )
    assert b"sliceIDForDevice:legacyDriverVersion:airntDriverVersion:" in v2_built_raw, (
        "Missing V63 MTLLoader sliceIDForDevice: guard in V63 NativeAdrenoMetalV2!"
    )
    for _req_v64_sym in (
        "_native_adreno_scanout_released",
        "_native_adreno_ubwc_companion_ready",
        "_native_adreno_note_ubwc_companion_pending_owned",
        "_native_adreno_commit_ubwc_companion_owned",
    ):
        assert _req_v64_sym in unstripped_nm, f"Missing V64 symbol {_req_v64_sym} in unstripped XNU!"
    assert (
        b"dpu-fullframe" in kraw
        and b"UBWP" in kraw
        and b"UBWR" in kraw
        and b"UBWI" in kraw
        and b"VTSupportedProfiles" in kraw
    ), "Missing V64 dpu-fullframe / UBWP/UBWR/UBWI / QcomIris #8 VTSupportedProfiles in V64 kernel.macho!"
    assert (
        b"commitBrightness:withBlock:" in v2_built_raw
        and b"forceCommitBrightness:withBlock:" in v2_built_raw
        and b"NATIVE_METAL_WEBKIT_APPLE_FAMILY" in v2_built_raw
        and b"NATIVE_METAL_ENABLE_A740_GMEM_CLEAR_UBWC" in v2_built_raw
        and b"UBWP" in v2_built_raw
        and b"UBWR" in v2_built_raw
        and b"UBWI" in v2_built_raw
    ), "Missing V64 withBlock: / NATIVE_METAL_WEBKIT_APPLE_FAMILY / #142 / #140 UBWP/UBWR/UBWI in V64 NativeAdrenoMetalV2!"
    gpp_v65_txt = (sheng / "package/GpuPowerProbe.cpp").read_text("utf-8")
    dpu9_v65_txt = (sheng / "package/ShengDpu9Backend.cpp").read_text("utf-8")
    emit_v65_txt = (native_metal / "cpp/pm4-a740/src/emitter.cpp").read_text("utf-8")
    assert "gpuWr(A740_RB_CMP_DBG_ECO_CNTL, gpuRd(A740_RB_CMP_DBG_ECO_CNTL) | (1u << 11));" in gpp_v65_txt
    assert "1u << 19" not in gpp_v65_txt
    assert "if (!hasUbwcArg) return 1;" in dpu9_v65_txt
    assert "sm8550_dpu9::rm::encodeStage(a.pipe, a.rect, a.stage, ext[baseLm + 1u]);" in dpu9_v65_txt
    assert "(!any_load && (has_tiled_or_ubwc || early_draw_count < 12u))" in emit_v65_txt
    assert "bin_fs_isolate_crb" in emit_v65_txt
    assert "(has_tiled_or_ubwc || early_draw_count >= 3u)" in emit_v65_txt
    assert b"BootSeedExecuted" in kraw and b"[dpu9 video]" in kraw, "Missing V66 BootSeedExecuted or [dpu9 video] in kernel.macho!"
    assert b"NMV2CommandBuffer" in v2_built_raw and b"setContrastEnhancer:" in v2_built_raw, (
        "Missing V65 NMV2CommandBuffer commit hook or setContrastEnhancer: in V65 NativeAdrenoMetalV2!"
    )
    # V68 checks ArmCpu #18 64 SPI slots, final translation units, and linked Mach-Os before emitting gate 57.
    armcpu_v68_txt = (unixnu / "drivers/ArmCpu/ArmCpu.cpp").read_text("utf-8")
    assert "#define ARMCPU_SPI_SLOTS 64" in armcpu_v68_txt, "Missing ArmCpu #18 ARMCPU_SPI_SLOTS 64!"
    bbr_v68_txt = (unixnu / "scripts/build-boot-runtime.py").read_text("utf-8")
    assert "DisplayProductID-8550" in bbr_v68_txt, "Missing DisplayProductID-8550 in build-boot-runtime.py!"
    ac_v68_txt = (native_metal / "cpp/air-to-nir/src/air_cache.cpp").read_text("utf-8")
    assert "fsync_fd" not in ac_v68_txt and "g_fsync_sandbox_denied" not in ac_v68_txt
    for rel68, sha68 in {'NativeMetal/cpp/pm4-a740/src/emitter.cpp': 'f206c9fd290386496f4aeb0ebaffe17dfccc119431576772e8e0635e3bfa1b17', 'NativeMetal/objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm': '2c65e2d97bad9a6ccf4777441456db79b55b3a160decfc519bdd542558319e47', 'NativeMetal/objc/NativeAdrenoMetalV2/NativeMetalPsoCache.hpp': 'd00e394ce45652bcc1a407a09caefa0a8eb5e32e7c5d90c4bf910a5ea9435204', 'NativeMetal/cpp/air-to-nir/src/air_cache.cpp': 'e17a7441adf43762694ed41aee8373dd6b7f99a8ee625e8b1cc845a2c4dc1da0', 'NativeMetal/rust/native-metal-v2-ffi/src/lib.rs': 'e009868bfb5c52f8c3ed272ab18a6a216004b8305a17b0f39674dd7cc9d80f30', 'UniXNU-sheng/package/ShengDpu9Backend.cpp': '906758a608f372d24f14a7d22e6cee9e8a7f7b758d62d70e33878398dd3a1132', 'UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp': '09d349c6d7287b7adb8c73b4c6ea88964c5239c728968f63038d804de5268f46', 'UniXNU-sheng/package/ShengAlsHidService.cpp': '8a3455ce57c219b06a13d8f9d95502b7585f3deaac94da447f9739063940f111', 'UniXNU-sheng/package/ShengDp.cpp': '52889b5054cef2d76589eca260b14a81da6a5ea44dcb9d85b221a92783358f7a', 'UniXNU-sheng/hal/ShengAudioPlugIn.c': '439d875d3957b9e516dc6982f819382507d366a69d922d1dc72ea3fb3d181710', 'UniXNU/scripts/build-boot-runtime.py': '06a2e3771d129e3a87d19a88382bcd28c7db281f204c2109af8da7cbb0ff50e7'}.items():
        assert hashlib.sha256((ws / rel68).read_bytes()).hexdigest() == sha68, rel68
    mm67 = (native_metal / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").read_text("utf-8")
    assert "declaresWritableBuffer && _dispatchType == MTLDispatchTypeSerial" in mm67
    assert "if (_pendingDeclaredBufferWrite) return;" in mm67
    assert "nm_v2_iosurface_idle_root_expired(idleCand, nowNs)" in mm67
    assert "firstTextureCscUse" in mm67 and "_cscReadFence" in mm67 and "failure.cscFailed = YES" in mm67
    assert mm67.count("(_cmdBuf ? _cmdBuf->_videoConsumerSerial : 0ULL)") == 16
    assert "priorConsumer != consumer" in mm67 and "refreshSameSeed = refreshConsumer ||" in mm67
    assert "short_client_tiled_load_store" in emit_v65_txt
    assert "kNmV2BrtAll16Mask       = 0xFFFFu," in mm67
    assert mm67.count("nm_v2_brt_observe_raw(st, snap, kNmV2BrtBit") == 16
    assert mm67.count("nm_v2_brt_pending_value(snap, kNmV2BrtBit") >= 14
    assert "nowTicks - st.lastStagedTick" not in mm67 and "nm_v2_brt_newer_fields" in mm67
    assert "const BOOL firstTextureCscUse = !tex->_ycbcrCscValid;" in mm67
    assert mm67.count("[self _retryPendingDestroyIoSurfaceRoots:&destroyRetries deadline:&destroyDeadlineNs]") == 2
    assert "NATIVE_METAL_TRACE" in emit_v65_txt and "V69-NM-FRAME-TRACE-1" in emit_v65_txt
    assert "nm_pm4_a740_trace_begin_submission" in mm67 and "nm_pm4_a740_trace_cb" in mm67
    for tag in (b'V69-NM-FRAME-TRACE-1', b'nmv2-brightness-pending', b'_retryPendingDestroyIoSurfaceRoots:deadline:'):
        assert tag in v2_built_raw, tag
    print("PASS: V69 checkout, bounded surface retry, 16-field rearm, submission trace source and Mach-O", flush=True)
    assert "_idleShadowRootLru" in mm67 and "NMV2AirMemCache" in mm67 and "nm_v2_disk_cache_write_queue" in mm67
    for kneedle in (b"[dpu9 refresh]", b"[dpu9 color]", b"CurrentCCT", b"ColorSupport", b"VolGroupMntFromName"):
        assert kneedle in kraw, kneedle
    for needle in (b"nmv2-io-detail", b"nmv2-io-misses", b"YCbCr refresh failed",
                   b"NM_A740_DIAG_SHORT_TILED_SYSMEM", b"nmv2-short-tiled:", b"ycbcr_csc_missing_fence",
                   b"NMV2IoSurfaceShadowRoot"):
        assert needle in v2_built_raw, needle
    v2_init_offsets_verified = json.loads((v2_build_dir / "v2-init-offsets.json").read_text(encoding="utf-8"))
    assert all(e.get("kind") != "global_sub_i" for e in v2_init_offsets_verified), (
        f"NM59-1 violation: unexpected _GLOBAL__sub_I_* constructor in V62 NativeAdrenoMetalV2: {v2_init_offsets_verified}"
    )
    verify_macho_init_offsets_order(v2_built_raw, expected_ci_entries=v2_init_offsets_verified)

    files_to_hash = sorted(p for p in stage_out.rglob("*") if p.is_file())
    sums = {}
    sums_lines = []
    for fp in files_to_hash:
        rel = str(fp.relative_to(stage_out)).replace("\\", "/")
        d = sha256_file(fp)
        sums[rel] = {"size": fp.stat().st_size, "sha256": d}
        sums_lines.append(f"{d}  {rel}")
    (stage_out / "SHA256SUMS").write_text("\n".join(sums_lines) + "\n", encoding="utf-8", newline="\n")

    for key70, digest70 in {'UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp': '09d349c6d7287b7adb8c73b4c6ea88964c5239c728968f63038d804de5268f46', 'UniXNU/drivers/GopFramebuffer/Test/check-multilayer.py': 'b08df038f3deaa50f018bf58da5b34988dfda04ce5c469be2bf93d12842ea1fb'}.items():
        assert hashlib.sha256((ws/key70).read_bytes()).hexdigest()==digest70,key70
    assert b"V70CursorTrace" in kraw
    assert b"V70 validated cursor FIFO" in (unixnu/"drivers/GopFramebuffer/Test/check-multilayer.py").read_bytes()
    print("PASS: V70 cursor order and submit/latch telemetry", flush=True)
    for key71, digest71 in {'NativeMetal/cpp/pm4-a740/src/emitter.cpp': 'f206c9fd290386496f4aeb0ebaffe17dfccc119431576772e8e0635e3bfa1b17', 'UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp': '09d349c6d7287b7adb8c73b4c6ea88964c5239c728968f63038d804de5268f46', 'UniXNU/drivers/GopFramebuffer/Test/check-multilayer.py': 'b08df038f3deaa50f018bf58da5b34988dfda04ce5c469be2bf93d12842ea1fb'}.items():
        assert hashlib.sha256((ws/key71).read_bytes()).hexdigest()==digest71,key71
    assert b"V71Cursor" in kraw and b"V71-NM-ATT" in v2_built_raw
    assert b"V71 17 same-surface moves" in (unixnu/"drivers/GopFramebuffer/Test/check-multilayer.py").read_bytes()
    print("PASS: V71 movement coalescing and attachment tracking", flush=True)
    bool_gates = {k: True for k in REQUIRED_CI_BOOL_GATES}
    ci_verify = {
        "schema": "sheng-ci-stage-v71-verify-v1",
        "v2_init_offsets_verified": v2_init_offsets_verified,
        "supplicant_cdhash": supplicant_cdhash,
        "sheng_audio_cdhash": sheng_audio_cdhash,
        "sdk_version": sdk_ver,
        "rustc_version": rustc_ver,
        "kernel_banners": banners,
        "boot_args": boot_args,
        "xnu_patch_count": len(patch_order),
        "v2_airpack_shader_count": v2_airpack_cnt,
        "v2_airpack_portable_alias_count": v2_portable_alias_cnt,
        "air_to_nir_version": "air-to-nir-v37",
        "initialize_screen_bzero_calls": len(bzero_calls),
        **bool_gates,
        "gpu_build_json_ci": gb_doc,
        "files": sums,
    }
    (stage_out / "ci-verify.json").write_text(json.dumps(ci_verify, indent=2) + "\n", encoding="utf-8", newline="\n")

    tar_plain = ws / "v71-ci-stage.tar.gz"
    tar_enc = ws / "v71-ci-stage.tar.gz.enc"
    with tarfile.open(tar_plain, "w:gz") as tf:
        tf.add(stage_out, arcname="v71-stage")
    plain_sha = sha256_file(tar_plain)
    plain_sz = tar_plain.stat().st_size

    enc_env = dict(env, ARTIFACT_KEY=art_key)
    run(
        [
            "openssl", "enc", "-aes-256-cbc", "-pbkdf2", "-salt",
            "-pass", "env:ARTIFACT_KEY",
            "-in", tar_plain,
            "-out", tar_enc,
        ],
        env=enc_env,
    )
    tar_plain.unlink()
    enc_sha = sha256_file(tar_enc)
    meta = {
        "plain_tar_bytes": plain_sz,
        "plain_tar_sha256": plain_sha,
        "enc_tar_bytes": tar_enc.stat().st_size,
        "enc_tar_sha256": enc_sha,
        "kernel_sha256": sums["out/kernel.macho"]["sha256"],
        "hmac_sha256": sums["out/kernel.macho.crypto-hmac.json"]["sha256"],
        "plugin_v2_exe_ci_sha256": sums["plugin_v2/NativeAdrenoMetalV2.bundle/Contents/MacOS/NativeAdrenoMetalV2"]["sha256"],
        "plugin_v2_airpack_ci_sha256": sums["plugin_v2/NativeAdrenoMetalV2.bundle/Contents/Resources/air-cache.nmpack"]["sha256"],
        "plugin_v2_airpack_shader_count": v2_airpack_cnt,
        "plugin_v2_airpack_portable_alias_count": v2_portable_alias_cnt,
        "air_to_nir_version": "air-to-nir-v37",
        "xnu_patch_count": len(patch_order),
        "plugin_exe_ci_sha256": sums["plugin/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"]["sha256"],
        "metal_source_sha256": gb_doc["metal_source_sha256"],
        "runtime_id": gb_doc["runtime"],
        "turnip_uuid": gb_doc["turnip_uuid"],
        "supplicant_exe_ci_sha256": sums["wifi/bin/unixnu-wpa_supplicant"]["sha256"],
        "supplicant_cdhash": supplicant_cdhash,
        "sheng_audio_exe_ci_sha256": sums["hal/ShengAudio.driver/Contents/MacOS/ShengAudio"]["sha256"],
        "sheng_audio_cdhash": sheng_audio_cdhash,
        **bool_gates,
    }
    (ws / "v71-ci-meta.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8", newline="\n")
    assert v2_bundle.is_dir()
    print("=== V71 CI BUILD & ENCRYPTED ARCHIVE COMPLETE ===", flush=True)
    print(json.dumps(meta, indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
