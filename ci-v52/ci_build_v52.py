#!/usr/bin/env python3
"""GitHub Actions macos-26 builder for V48 macOS 27.3 (26C5035r) stage:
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
EXPECTED_XNU_PATCH_COUNT_V48 = 193
EXPECTED_V48_OVERLAY_FILE_COUNT = 251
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
    "v52_ufs_stage1_wbis_probe_data_only_and_zero_poison_rollback_verified",
)
assert len(REQUIRED_CI_BOOL_GATES) == 44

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
) -> list[Path]:
    expected_arch = "arm64e" if arm64e else "arm64"
    libs = [mesa_bld / rel for rel in MESA_COMPILER_LIBS]
    gen_hdrs = [mesa_bld / rel for rel in MESA_GENERATED_HEADERS]

    def archives_ready() -> bool:
        if not all(p.is_file() for p in libs) or not all(p.is_file() for p in gen_hdrs):
            return False
        arch_out = subprocess.run(["lipo", "-archs", str(libs[0])], capture_output=True, text=True)
        return arch_out.returncode == 0 and expected_arch in arch_out.stdout.split()

    if archives_ready():
        print(f"Reusing cached {expected_arch} Mesa 11 static compiler archives in {mesa_bld}", flush=True)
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

    if (mesa_bld / "build.ninja").is_file():
        shutil.rmtree(mesa_bld)
    mesa_bld.parent.mkdir(parents=True, exist_ok=True)
    run([*setup_cmd, *options], env=clean_env)
    run(["ninja", "-C", mesa_bld, f"-j{os.cpu_count() or 6}", *MESA_COMPILER_LIBS], env=clean_env)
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
    run(["strip", "-x", v2_exe], env=plugin_env)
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
                "#include <unordered_set>\n\n"
                f"typedef {real_ty} WsReal;\n\n"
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
                "- (void)setSDRBrightness:(WsReal)v { _sdr = v; }\n"
                "- (WsReal)maximumBrightness { return _maxB; }\n"
                "- (void)setMaximumBrightness:(WsReal)v { _maxB = v; }\n"
                "- (WsReal)brightnessLimit { return _limit; }\n"
                "- (void)setBrightnessLimit:(WsReal)v { _limit = v; }\n"
                "- (WsReal)indicatorBrightness { return _ind; }\n"
                "- (void)setIndicatorBrightness:(WsReal)v { _ind = v; }\n"
                "- (WsReal)indicatorBrightnessLimit { return _indLim; }\n"
                "- (void)setIndicatorBrightnessLimit:(WsReal)v { _indLim = v; }\n"
                "- (WsReal)ambient { return _amb; }\n"
                "- (void)setAmbient:(WsReal)v { _amb = v; }\n"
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
                "    gMockWsServer = [NmMockCAWindowServer new];\n"
                "    NmMockCAWindowServerDisplay *d1 = [NmMockCAWindowServerDisplay new];\n"
                "    gMockWsServer.displays = @[d1];\n"
                "    nm_v2_window_server_edr_and_pacing_init();\n"
                "    // Constructor must NOT call commitBrightness: at dlopen time (allowCommit=false)\n"
                "    if (d1->_commitCount != 0) return 10;\n"
                "    // Verify @try/@catch absorbs any early IOMFB exception without aborting WindowServer\n"
                "    d1->_throwOnCommit = YES;\n"
                "    (void)[d1 beginExternalUpdate:nullptr usingSoftwareRenderer:0];\n"
                "    d1->_throwOnCommit = NO;\n"
                "    (void)[d1 beginExternalUpdate:nullptr usingSoftwareRenderer:0];\n"
                "    if (!std::isfinite((double)d1->_sdr) || std::fabs((double)d1->_sdr - 500.0) > 1e-2) return 11;\n"
                "    if (!std::isfinite((double)d1->_limit) || std::fabs((double)d1->_limit - 500.0) > 1e-2) return 12;\n"
                "    if (!std::isfinite((double)d1->_ind) || std::fabs((double)d1->_ind - 0.0) > 1e-2) return 13;\n"
                "    if (!std::isfinite((double)d1->_amb) || std::fabs((double)d1->_amb - 100.0) > 1e-2) return 14;\n"
                "    if (d1->_commitCount < 1) return 15;\n"
                "    if (!std::isfinite(d1->_committedSdr) || std::fabs(d1->_committedSdr - 500.0) > 1e-2) return 16;\n"
                "    if (!std::isfinite(d1->_committedLimit) || std::fabs(d1->_committedLimit - 500.0) > 1e-2) return 17;\n"
                "    if (!std::isfinite(d1->_committedInd) || std::fabs(d1->_committedInd - 0.0) > 1e-2) return 18;\n"
                "    if (!std::isfinite(d1->_committedAmb) || std::fabs(d1->_committedAmb - 100.0) > 1e-2) return 19;\n"
                "    // Verify setter NaN sanitization rejects NaN back to finite defaults\n"
                "    [d1 setSDRBrightness:(WsReal)NAN];\n"
                "    [d1 setBrightnessLimit:(WsReal)NAN];\n"
                "    [d1 setIndicatorBrightness:(WsReal)NAN];\n"
                "    [d1 setAmbient:(WsReal)NAN];\n"
                "    if (!std::isfinite((double)[d1 SDRBrightness]) || std::fabs((double)[d1 SDRBrightness] - 500.0) > 1e-2) return 21;\n"
                "    if (!std::isfinite((double)d1->_sdr) || std::fabs((double)d1->_sdr - 500.0) > 1e-2) return 22;\n"
                "    if (!std::isfinite((double)d1->_limit) || std::fabs((double)d1->_limit - 500.0) > 1e-2) return 23;\n"
                "    if (!std::isfinite((double)d1->_ind) || std::fabs((double)d1->_ind - 0.0) > 1e-2) return 24;\n"
                "    if (!std::isfinite((double)d1->_amb) || std::fabs((double)d1->_amb - 100.0) > 1e-2) return 25;\n"
                "    // Verify late-attached display initialized on beginExternalUpdate:usingSoftwareRenderer:\n"
                "    NmMockCAWindowServerDisplay *d2 = [NmMockCAWindowServerDisplay new];\n"
                "    gMockWsServer.displays = @[d1, d2];\n"
                "    (void)[d2 beginExternalUpdate:nullptr usingSoftwareRenderer:0];\n"
                "    if (!std::isfinite((double)d2->_sdr) || std::fabs((double)d2->_sdr - 500.0) > 1e-2) return 31;\n"
                "    if (!std::isfinite((double)d2->_limit) || std::fabs((double)d2->_limit - 500.0) > 1e-2) return 32;\n"
                "    if (!std::isfinite((double)d2->_ind) || std::fabs((double)d2->_ind - 0.0) > 1e-2) return 33;\n"
                "    if (!std::isfinite((double)d2->_amb) || std::fabs((double)d2->_amb - 100.0) > 1e-2) return 34;\n"
                "    if (d2->_commitCount < 1) return 35;\n"
                "    // Cure M50-2: commitBrightness: returning NO (NativeLegacyDisplay brightness ctl disabled -1)\n"
                "    // without throwing MUST still latch on frame 1 so 10 frames execute commitBrightness: ONCE!\n"
                "    NmMockCAWindowServerDisplay *d3 = [NmMockCAWindowServerDisplay new];\n"
                "    d3->_returnNoOnCommit = YES;\n"
                "    gMockWsServer.displays = @[d1, d2, d3];\n"
                "    for (int f = 0; f < 10; ++f) {\n"
                "      (void)[d3 beginExternalUpdate:nullptr usingSoftwareRenderer:0];\n"
                "    }\n"
                "    if (d3->_commitCount != 1) return 41;\n"
                "    // Cure NM51-3: even when pre-login loginwindow leaves raw ambient < 0 (allFinite == false)\n"
                "    // after latching, !alreadyLatched MUST prevent commitBrightness: from firing again!\n"
                "    for (int f = 0; f < 10; ++f) {\n"
                "      d3->_amb = (WsReal)-1.0;\n"
                "      (void)[d3 beginExternalUpdate:nullptr usingSoftwareRenderer:0];\n"
                "    }\n"
                "    if (d3->_commitCount != 1) return 42;\n"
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




V52_UFS_ROLLBACK_TEST_CPP = '// SPDX-License-Identifier: BSD-2-Clause-Patent\n// Gate 44 standalone C++20 verification of V52 Cure K52-1:\n//   1. QcomDwc3-matched Stage-1 WB-IS constants (CBAR=0x1f300, Bypass=0x10000, SCTLR=0x1067, TCR IS-walks, l1[0..1]==0)\n//   2. ufsAtosCheck writes 0x804 (upper 32 bits) BEFORE 0x800 (lower 32 bits ATOS trigger)\n//   3. probeUfsCoherence data-only probe + atomic rollback to CBAR=0x10000 / SCTLR=0 / WC UTRL (-4 non-snoop, -5 unpoison recovery)\n#include <array>\n#include <cassert>\n#include <cstdint>\n#include <cstdio>\n#include <cstring>\n#include <vector>\n#include "SmmuTakeover.h"\n\nnamespace v52_gate44_sim {\n\nstruct SimMmio {\n    std::array<uint32_t, 0xd0000 / 4> smmu{};\n    std::array<uint32_t, 64> hc{};\n    std::vector<unsigned> cbWriteOffsets;\n    uint64_t atosTriggeredAddr = 0;\n    bool simulateSnoop = true;\n    bool simulatePoisonOnProbe = false;\n    bool queueStopped = false;\n    bool queueStarted = false;\n    bool nopOk = true;\n\n    void reset() {\n        smmu.fill(0);\n        hc.fill(0);\n        cbWriteOffsets.clear();\n        atosTriggeredAddr = 0;\n        smmu[0x20 / 4] = 0x40000080U; // S1TS=1, ATOSNS=0 (so ATOS is exercised!)\n        smmu[0x24 / 4] = 0x60000046U; // pages=128, banks=70\n        smmu[0x28 / 4] = 0x5222U;     // 40-bit IAS/OAS/UBS, PTFSv8 4K\n        hc[0x34 / 4] = 1U;            // HCE=1\n        hc[0x30 / 4] = 0x0fU;         // HCS ready\n        hc[0x60 / 4] = 1U;            // UTRLRSR=1\n    }\n\n    uintptr_t cbOffset(unsigned bank) const { return (128U + bank) * 4096U; }\n\n    uint32_t readSmmu(unsigned off) const { return smmu.at(off / 4); }\n    void writeSmmu(unsigned off, uint32_t val) {\n        smmu.at(off / 4) = val;\n        const unsigned bank68Cb = (128U + 68U) * 4096U;\n        if (off >= bank68Cb && off < bank68Cb + 4096U) {\n            const unsigned rel = off - bank68Cb;\n            cbWriteOffsets.push_back(rel);\n            if (rel == 0x800U) {\n                // ARM SMMUv2 ATOS trigger on write to 0x800: upper 32 bits MUST already be in 0x804!\n                const uint32_t hi = smmu.at((bank68Cb + 0x804U) / 4);\n                atosTriggeredAddr = (uint64_t(hi) << 32) | (val & ~0xfffU);\n                // Valid 1:1 translation only for [2 GiB, 64 GiB) when CBAR=0x1f300 and SCTLR=0x1067\n                const uint32_t sctlr = smmu.at((bank68Cb + 0x0U) / 4);\n                const uint32_t cbar = smmu.at((0x1000U + 4U * 68U) / 4);\n                if (sctlr == kUfsSmmuSctlrOn && cbar == kUfsSmmuCbarWbIs &&\n                    atosTriggeredAddr >= (2ULL << 30) && atosTriggeredAddr < (64ULL << 30)) {\n                    smmu.at((bank68Cb + 0x50U) / 4) = uint32_t(atosTriggeredAddr);\n                    smmu.at((bank68Cb + 0x54U) / 4) = uint32_t(atosTriggeredAddr >> 32);\n                } else {\n                    smmu.at((bank68Cb + 0x50U) / 4) = 1U; // PAR.F = 1 fault!\n                }\n                smmu.at((bank68Cb + 0x8f0U) / 4) = 0U;\n            }\n        }\n    }\n};\n\nstatic bool simAtosCheck(SimMmio &m, unsigned bank, uint64_t pa) {\n    const unsigned cb = m.cbOffset(bank);\n    const uint64_t page = pa & ~0xfffULL;\n    m.writeSmmu(cb + 0x804U, static_cast<uint32_t>(page >> 32));\n    m.writeSmmu(cb + 0x800U, static_cast<uint32_t>(page));\n    if (m.readSmmu(cb + 0x8f0U) & 1U) return false;\n    const uint32_t parLo = m.readSmmu(cb + 0x50U), parHi = m.readSmmu(cb + 0x54U);\n    if (parLo & 1U) return false;\n    const uint64_t out = ((static_cast<uint64_t>(parHi) << 32) | parLo) & 0x0000fffffffff000ULL;\n    return out == page;\n}\n\nstatic void simRollbackBypass(SimMmio &m, unsigned bank) {\n    const unsigned cb = m.cbOffset(bank);\n    m.writeSmmu(cb + 0x0U, 0U);\n    m.writeSmmu(0x1800U + 4U * bank, 1U);\n    m.writeSmmu(0x1000U + 4U * bank, kUfsSmmuCbarBypass);\n    m.writeSmmu(cb + 0x20U, 0U);\n    m.writeSmmu(cb + 0x24U, 0U);\n    m.writeSmmu(cb + 0x28U, 0U);\n    m.writeSmmu(cb + 0x2cU, 0U);\n    const uint32_t fsr = m.readSmmu(cb + 0x58U);\n    if (fsr & (1U << 30)) m.writeSmmu(cb + 0x8U, 1U);\n    if (fsr & kUfsSmmuFaults) m.writeSmmu(cb + 0x58U, 0U);\n    m.writeSmmu(cb + 0x618U, 0U);\n    m.writeSmmu(cb + 0x7f0U, 0U);\n}\n\nstruct ProbeOutcome {\n    bool coherent = false;\n    bool probeDataOnly = false;\n    bool listUncached = false;\n    bool poisoned = false;\n    bool ready = true;\n    int32_t probed = 0;\n};\n\nstatic ProbeOutcome runSimulatedProbe(SimMmio &m) {\n    ProbeOutcome st{};\n    const unsigned bank = 68U;\n    const unsigned cb = m.cbOffset(bank);\n    uint32_t tcr2 = 0;\n    assert(ufsSmmuSupports36BitStage1(m.readSmmu(0x20U), m.readSmmu(0x28U), &tcr2));\n    assert(tcr2 == (2U | (7U << 15)));\n\n    alignas(4096) uint64_t l1[512];\n    const uint64_t tblPa = 0x8c2000000ULL;\n    ufsSmmuFillIdentityL1(l1, tblPa);\n    assert(l1[0] == 0ULL && l1[1] == 0ULL);\n    assert(l1[2] == ((2ULL << 30) | kUfsSmmuBlockWbIs));\n\n    m.writeSmmu(cb + 0x0U, 0U);\n    m.writeSmmu(0x1800U + 4U * bank, 1U);\n    m.writeSmmu(0x1000U + 4U * bank, kUfsSmmuCbarWbIs);\n    m.writeSmmu(cb + 0x20U, uint32_t(tblPa));\n    m.writeSmmu(cb + 0x24U, uint32_t(tblPa >> 32));\n    m.writeSmmu(cb + 0x28U, 0U);\n    m.writeSmmu(cb + 0x2cU, 0U);\n    m.writeSmmu(cb + 0x10U, tcr2);\n    m.writeSmmu(cb + 0x30U, kUfsSmmuTcr36);\n    m.writeSmmu(cb + 0x38U, kUfsSmmuMairWb);\n    m.writeSmmu(cb + 0x3cU, 0U);\n    assert((m.readSmmu(0x1000U + 4U * bank) & 0x30000U) == 0x10000U);\n    m.writeSmmu(cb + 0x0U, kUfsSmmuSctlrOn);\n\n    // High >4 GiB ATOS check ONLY passes if 0x804 was written BEFORE 0x800!\n    assert(simAtosCheck(m, bank, 0x8cb5e9000ULL));\n    assert(!simAtosCheck(m, bank, 0x0ULL)); // Null DMA below 2 GiB MUST fault!\n\n    uint8_t ref[4096]{}, probe[4096]{};\n    std::memcpy(ref, "EFI PART", 8);\n    const uint8_t fills[3] = {0x5A, 0xA5, 0x3C};\n    bool ok = true;\n    st.coherent = false;\n    st.probeDataOnly = true;\n    for (unsigned r = 0; ok && r < 3; ++r) {\n        std::memset(probe, fills[r], sizeof(probe));\n        assert(!st.coherent && st.probeDataOnly);\n        if (m.simulatePoisonOnProbe) {\n            st.poisoned = true;\n            st.ready = false;\n            m.hc[0x20 / 4] = 0x20000U; // Fatal status in IS\n            m.smmu[0x48 / 4] = 1U;     // GFSR set\n            ok = false;\n            break;\n        }\n        if (m.simulateSnoop) {\n            std::memcpy(probe, ref, sizeof(probe));\n        }\n        if (std::memcmp(probe, ref, sizeof(probe)) != 0) ok = false;\n    }\n    st.probeDataOnly = false;\n    st.coherent = ok && !st.poisoned;\n    if (st.coherent) {\n        st.probed = 1;\n    } else {\n        simRollbackBypass(m, bank);\n        if (m.smmu[0x48 / 4]) m.smmu[0x48 / 4] = 0U;\n        st.listUncached = true;\n        if (st.poisoned || !st.ready) {\n            st.poisoned = false;\n            m.hc[0x20 / 4] = 0U; // Clear IS before hostStopQueue!\n            m.queueStopped = (m.hc[0x20 / 4] == 0U && (m.hc[0x34 / 4] & 1U) != 0U);\n            m.queueStarted = m.queueStopped;\n            if (m.queueStopped && m.queueStarted && m.nopOk) {\n                st.ready = true;\n                st.probed = -5;\n            } else {\n                st.poisoned = true;\n                st.ready = false;\n                st.probed = -6;\n            }\n        } else {\n            st.ready = true;\n            st.probed = -4;\n        }\n    }\n    return st;\n}\n\n} // namespace v52_gate44_sim\n\nint main() {\n    using namespace v52_gate44_sim;\n    static_assert(kUfsSmmuCbarBypass == 0x10000U);\n    static_assert(kUfsSmmuCbarWbIs == 0x1f300U);\n    static_assert(kUfsSmmuSctlrOn == 0x1067U);\n    static_assert(kUfsSmmuTcr36 == (28U | (1U << 8) | (1U << 10) | (3U << 12) | (1U << 23)));\n\n    // Case 1: Hardware WB-IS snoop succeeds across all 3 rounds\n    {\n        SimMmio m;\n        m.reset();\n        m.simulateSnoop = true;\n        const auto out = runSimulatedProbe(m);\n        assert(out.coherent && !out.probeDataOnly && !out.listUncached && !out.poisoned && out.ready && out.probed == 1);\n        assert(m.readSmmu(0x1000U + 4U * 68U) == kUfsSmmuCbarWbIs);\n        assert(m.readSmmu(m.cbOffset(68U) + 0x0U) == kUfsSmmuSctlrOn);\n    }\n\n    // Case 2: Non-snooping DMA rolls back cleanly with 0 poison (probed == -4, CBAR=0x10000, SCTLR=0, WC UTRL)\n    {\n        SimMmio m;\n        m.reset();\n        m.simulateSnoop = false;\n        const auto out = runSimulatedProbe(m);\n        assert(!out.coherent && !out.probeDataOnly && out.listUncached && !out.poisoned && out.ready && out.probed == -4);\n        assert(m.readSmmu(0x1000U + 4U * 68U) == kUfsSmmuCbarBypass);\n        assert(m.readSmmu(m.cbOffset(68U) + 0x0U) == 0U);\n    }\n\n    // Case 3: Fault-induced poison recovers queue cleanly via IS clear + stop/start + NOP (probed == -5, 0 poison!)\n    {\n        SimMmio m;\n        m.reset();\n        m.simulateSnoop = false;\n        m.simulatePoisonOnProbe = true;\n        const auto out = runSimulatedProbe(m);\n        assert(!out.coherent && !out.probeDataOnly && out.listUncached && !out.poisoned && out.ready && out.probed == -5);\n        assert(m.queueStopped && m.queueStarted && m.smmu[0x48 / 4] == 0U && m.hc[0x20 / 4] == 0U);\n        assert(m.readSmmu(0x1000U + 4U * 68U) == kUfsSmmuCbarBypass);\n        assert(m.readSmmu(m.cbOffset(68U) + 0x0U) == 0U);\n    }\n\n    std::puts("PASS: Gate 44 V52 ShengUfs Stage-1 WB-IS CBAR=0x1f300, ATOS 0x804->0x800, data-only probe, & zero-poison rollback");\n    return 0;\n}\n'

def run_v52_ufs_stage1_wbis_probe_and_rollback_gate(
    sheng: Path,
    sdk_path: str,
    env: dict[str, str],
    asan_env: dict[str, str],
) -> None:
    """Gate 44 (v52_ufs_stage1_wbis_probe_data_only_and_zero_poison_rollback_verified):
      Verify ShengUfs Cure K52-1 source invariants and compile+run Gate 44 Stage-1 WB-IS + ATOS 0x804->0x800 +
      data-only probe + zero-poison atomic rollback simulation under ASan/UBSan on macOS.
    """
    ufs_dir = sheng / "drivers/ShengUfs"
    st_txt = (ufs_dir / "SmmuTakeover.h").read_text("utf-8")
    rc_txt = (ufs_dir / "RootCommands.h").read_text("utf-8")
    nu_txt = (ufs_dir / "NativeUfs.cpp").read_text("utf-8")
    assert "kUfsSmmuCbarBypass = 1U << 16;" in st_txt
    assert "kUfsSmmuCbarWbIs = (1U << 16) | (0xfU << 12) | (3U << 8);" in st_txt
    assert "kUfsSmmuSctlrOn = 1U | (1U << 1) | (1U << 2) | (1U << 5) | (1U << 6) | (1U << 12);" in st_txt
    assert "kUfsSmmuTcr36 = 28U | (1U << 8) | (1U << 10) | (3U << 12) | (1U << 23);" in st_txt
    assert "l1[0] = (tblPa & ~0xfffULL) | 3ULL;" not in st_txt
    assert "static bool gUfsProbeDataOnly = false;" in rc_txt
    assert "if (!gListUncached && !gUfsCoherent) cacheCivac (slot.utrd, 32);" in rc_txt
    assert "if (gUfsCoherent || gUfsProbeDataOnly) {" in rc_txt
    assert "} else if (gUfsProbeDataOnly) {" in rc_txt
    atos_pos = nu_txt.index("static bool ufsAtosCheck")
    assert nu_txt.index("write32 (cb, 0x804,", atos_pos) < nu_txt.index("write32 (cb, 0x800,", atos_pos)
    assert "write32 (gHost.smmu, 0x1000 + 4 * gUfsSmmuBank, kUfsSmmuCbarBypass);" in nu_txt
    assert "write32 (smmu, 0x1000 + 4 * gUfsSmmuBank, kUfsSmmuCbarWbIs);" in nu_txt
    assert "if (hostStopQueue (&recWhy) && hostStartQueue (&recWhy) && hostNop () == kIOReturnSuccess)" in nu_txt
    with tempfile.TemporaryDirectory(prefix="ufs_v52_gate44_") as td:
        td_p = Path(td)
        src_cpp = td_p / "v52_ufs_probe_rollback_test.cpp"
        out_bin = td_p / "v52_ufs_probe_rollback_test"
        src_cpp.write_text(V52_UFS_ROLLBACK_TEST_CPP.lstrip(), encoding="utf-8", newline="\n")
        run(
            [
                "xcrun", "clang++", "-isysroot", sdk_path, "-std=c++20", "-O2",
                "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                "-I", ufs_dir, src_cpp, "-o", out_bin,
            ],
            env=env,
        )
        run([out_bin], env=asan_env)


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

    # XnuPrelink #10 personality pruning unit tests
    run(["python3", "-m", "unittest", "discover", "-s", str(unixnu / "kits/XnuPrelink"), "-p", "test_fileset_emit.py"], env=env)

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

    unit_cpp = ci_dir / "v52_unit_test.cpp"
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
    # V52 Gate 44: ShengUfs Stage-1 WB-IS CBAR=0x1f300 + ATOS 0x804->0x800 + data-only probe + zero-poison rollback
    run_v52_ufs_stage1_wbis_probe_and_rollback_gate(sheng, sdk_path, env, asan_env)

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
            "xcrun", "clang++", "-std=c++20", "-O2", "-Wall", "-Wextra",
            "-Wno-missing-field-initializers", "-Werror", "-fsanitize=address,undefined",
            "-I", native_metal / "schema/include",
            "-I", pm4_dir / "include",
            "-I", pm4_dir / "third_party/mesa-registers",
            "-I", pm4_dir / "third_party/mesa-registers/generated",
            *(pm4_dir / s for s in PM4_SOURCES),
        ]
        run([*pm4_common_cmd, pm4_dir / "tests/pm4_a740_test.cpp", "-o", pm4_bin], env=env)
        run([pm4_bin, *rd_outs], env=asan_env)

        nm_v48_host_cpp = ci_dir / "v52_nativemetal_host_test.cpp"
        assert nm_v48_host_cpp.is_file(), f"Missing {nm_v48_host_cpp}"
        nm_v48_bin = td_path / "v52_nativemetal_host_test"
        run([*pm4_common_cmd, nm_v48_host_cpp, "-o", nm_v48_bin], env=env)
        run([nm_v48_bin], env=asan_env)

    for tb in tmp_bins:
        tb.unlink(missing_ok=True)


def main() -> int:
    ws = Path.cwd().resolve()
    ci_dir = ws / "repo/ci-v52"
    unixnu = ws / "UniXNU"
    sheng = ws / "UniXNU-sheng"
    native_metal = ws / "NativeMetal"
    sm8550 = ws / "Sm8550Platform-2dc650ca"
    uefi_font = ws / "uefi-font"
    shim_bin = ws / "shim-bin"
    stage_out = ws / "v52-stage-out"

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
        "UniXNU-sheng/drivers/ShengUfs/SmmuTakeover.h",
        "UniXNU-sheng/drivers/ShengUfs/tests/CompletionWait.cpp",
        "UniXNU-sheng/drivers/ShengUfs/tests/RootCommands.cpp",
        "UniXNU-sheng/drivers/ShengUfs/tests/RootCommandsBridge.cpp",
        "UniXNU-sheng/drivers/ShengUfs/tests/SmmuTakeover.cpp",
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

    # 3. Checkout & patch Mesa 85fda3b36405, build 11 static compiler .a archives (arm64e + host)
    sys.path.insert(0, str(tree / "scripts"))
    from mesa_patch_identity import validate_recorded_patches  # noqa: E402

    mesa_pins = json.loads((tree / "scripts/data/adreno-compiler-inputs.json").read_text(encoding="utf-8"))
    assert mesa_pins["mesa"]["commit"] == EXPECTED_MESA_COMMIT
    mesa_dir = tree / ".cache/mesa-work"
    fresh_mesa = checkout_pinned(mesa_dir, mesa_pins["mesa"], env)
    if fresh_mesa:
        for p_rel in mesa_pins["patches"]:
            run(["git", "-C", mesa_dir, "apply", tree / p_rel], env=env)
    else:
        try:
            validate_recorded_patches(tree, mesa_dir, mesa_pins)
        except Exception:
            run(["git", "-C", mesa_dir, "checkout", "-q", "--detach", "-f", mesa_pins["mesa"]["commit"]], env=env)
            run(["git", "-C", mesa_dir, "clean", "-fdx", "-q"], env=env)
            for p_rel in mesa_pins["patches"]:
                run(["git", "-C", mesa_dir, "apply", tree / p_rel], env=env)
    validate_recorded_patches(tree, mesa_dir, mesa_pins)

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
    )
    mesa_host_libs = ensure_mesa_compiler_archives(
        mesa_dir=mesa_dir,
        mesa_bld=mesa_host_bld,
        meson_bin=meson_bin,
        sdk_path=sdk_path,
        arm64e=False,
        env=env,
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

    files_to_hash = sorted(p for p in stage_out.rglob("*") if p.is_file())
    sums = {}
    sums_lines = []
    for fp in files_to_hash:
        rel = str(fp.relative_to(stage_out)).replace("\\", "/")
        d = sha256_file(fp)
        sums[rel] = {"size": fp.stat().st_size, "sha256": d}
        sums_lines.append(f"{d}  {rel}")
    (stage_out / "SHA256SUMS").write_text("\n".join(sums_lines) + "\n", encoding="utf-8", newline="\n")

    bool_gates = {k: True for k in REQUIRED_CI_BOOL_GATES}
    ci_verify = {
        "schema": "sheng-ci-stage-v52-verify-v1",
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

    tar_plain = ws / "v52-ci-stage.tar.gz"
    tar_enc = ws / "v52-ci-stage.tar.gz.enc"
    with tarfile.open(tar_plain, "w:gz") as tf:
        tf.add(stage_out, arcname="v52-stage")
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
        **bool_gates,
    }
    (ws / "v52-ci-meta.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8", newline="\n")
    assert v2_bundle.is_dir()
    print("=== V52 CI BUILD & ENCRYPTED ARCHIVE COMPLETE ===", flush=True)
    print(json.dumps(meta, indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
