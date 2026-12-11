#!/usr/bin/env python3
"""GitHub Actions macos-26 builder for V47 macOS 27.3 (26C5035r) stage:
  - Newly built `NativeAdrenoMetalV2.bundle` (`arm64e-apple-macos27.0`, zero Vulkan / Turnip / m2v / libLLVM linkage):
    * Rust `libnative_metal_v2_ffi.a` (`arm64e-apple-darwin`, `-Z build-std=std,panic_unwind`) + 7 PAC callback renames
      + `RustPacBoundary.c` + `rust-pac-rewrite.py`
    * Pinned Mesa `85fda3b36405bcaea8bffc64aa4f2651dc90770d` 11 static compiler archives
    * V47 NativeMetal V2 cures:
      - Cure M1: Complete Electron/Chromium 16x16 white-checkerboard & glyph-clipping cure (`gmem_a740.cpp` full 2-stage
        Adreno 740 6-RB CCU/UCHE drain before `RB_CCU_CACHE_CNTL` resize & `CP_WAIT_MEM_WRITES + WFI` after exact-rect
        `CP_BLIT`, `ib_writer.cpp` `!is_a750()` `ccu_saved` invalidation elision disabled, `emitter.cpp` Linear B2T/M2M
        `CCU_INVALIDATE_COLOR` + A740 `early_preamble` off, & `!coherent` UBWC flag-plane / owned-buffer dcache clean)
      - Cure M2: `NATIVE_METAL_SINGLE_SAMPLE=0` + `NATIVE_METAL_TIER2_ARGBUF=1` in `nm_air_precompile` matching runtime
        key hash 100%, `air-to-nir-v36` (`NMAIRPK1` `air-cache.nmpack`, `> 300` shaders), & surgical `#73` AIR
        (`air.abs_diff.{s,u}`, quadgroup sysvals, empty inline asm, `MD_OLD_NODE`, legacy MTLB v2.2 without `MDSZ`)
      - Cure M3: `WindowServer` `384 MiB` `_idleIoSurfaceLru` (`5.0s` TTL) + `aliasClass` shadow fallback + fast
        `_iosurfaceShadowRoot` `-getBytes:` + `CAWindowServerDisplay` `-SDRBrightness` NaN getter fallback
      - Preserved V46..V43 cures & clean `"Qualcomm Adreno 740"` branding (`0` `" (NativeMetal V2)"`, `0` `CASetDebugValue`)
  - Rebuilt V1 fallback `NativeAdrenoMetal.bundle` (100% preserved `runtime_id` & `turnip_uuid` across warm V1 shaders
    + `AdrenoMetal` PR `#87` `NBFunctionConstant : MTLFunctionConstant` + `/WebCore.framework/` & `/WebKit.framework/`)
  - Rebuilt `kernel.macho` + `kernel.macho.crypto-hmac.json`:
    * Cure K1: Default `gpu-owned-coherent=0`, `gpu-import-rw-coherent=0`, and `gpu-preempt=0` (`0` `gpu-owned-coherent=1`)
    * Cure K2: Idle-ring software context switch in `NativeAdrenoSubmit::driveSwitch()` (`softwareSwitchTo` clearing
      `CP_CONTEXT_SWITCH_CNTL = 0` when `!pendingOn(loaded)` and `RPTR == WPTR` & `RBBM_STATUS == 1`)
    * Cure K3: `Ath12kWifi` + `WifiNet.cpp` instant reconnect & fast scan cure (`host_link_up` `on_link_lost`, 28-byte
      `apple80211_bssid_data`, 8-byte `apple80211_country_code_data`, active 2.4/5 GHz scan pruning, & real `kAbortScan`)
    * Cure K4: `85 C` LPDDR5X DRAM trip & package-soak (`max(other, mem) >= 80 C`) joint CPU+GPU thermal co-throttling
    * Surgical upstream cherry-picks: `UniXNU #366` (strip DEVELOPMENT/UBSan overhead, >8 GiB 50%-capped idle compressor,
      `locationd` `OS_ACTIVITY_MODE=off` deadlock fix -> `192/192` XNU patches), `UniXNU #361` (`xnu-panic-screen.c`
      91-glyph trim), `GopFramebuffer #15` (with lockfree `native_adreno_ring_done_lockfree`), `RamBlock #6`, &
      `UniXNU-sheng #182` 9-line `ShengAudioService` per-client close-guard
    * Preserved V46..V5 kernel subsystems (Multitouch Trackpad `#10+#355+#179`, `ShengUfs #15`, Display-Sleep panic/wake
      /unblank cures, Orderly PSCI Shutdown/Restart `SDAM 0x48` clear, & XNU Patch `#192` `v46-edr-gpucache-cure.patch`).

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
EXPECTED_EXEC_ENV_V47 = b"exec-env=iconservicesagent|iconservicesd:FORCE_SOFTWARE_RENDERER=1"
EXPECTED_XNU_PATCH_COUNT_V47 = 192
EXPECTED_V47_OVERLAY_FILE_COUNT = 239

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
    "v47_airpack_single_sample_zero_v36_verified",
    "v47_ws_lru_384m_and_sdr_brightness_getter_verified",
    "v47_upstream_366_361_gop15_ramblock6_audio182_verified",
)
assert len(REQUIRED_CI_BOOL_GATES) == 37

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
) -> tuple[int, int, str]:
    air_dir = native_metal / "cpp/air-to-nir"
    precompile_env = dict(
        env,
        NATIVE_METAL_TIER2_ARGBUF="1",
        NATIVE_METAL_SINGLE_SAMPLE="0",
    )
    with tempfile.TemporaryDirectory(prefix="nm_v47_airpack_") as td:
        td_path = Path(td)
        worker_bin = td_path / "nm_air_precompile"
        air_unit_bin = td_path / "test_air_v6_unit"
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
        # Run full AIR->NIR->IR3 unit suite (incl. V47 air-to-nir-v36, abs_diff, quadgroup, inline asm, MTLB v2.2)
        air_unit_cpp = air_dir / "tests/test_air_v6_unit.cpp"
        if air_unit_cpp.is_file():
            run(
                [
                    *host_flags,
                    *(air_dir / "src" / s for s in AIR_SOURCES),
                    air_unit_cpp,
                    *mesa_host_libs,
                    "-lpthread", "-lm", "-lz",
                    "-o", air_unit_bin,
                ],
                env=precompile_env,
            )
            run([air_unit_bin], env=precompile_env)

        run(
            [
                *host_flags,
                *(air_dir / "src" / s for s in AIR_SOURCES),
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
        for fw in framework_roots:
            if not fw.is_dir():
                continue
            for mp in sorted(fw.rglob("*.metallib")):
                try:
                    if not mp.is_file():
                        continue
                    sz = mp.stat().st_size
                    if sz <= 0 or sz > 512 * 1024 * 1024:
                        continue
                    d = sha256_file(mp)
                except OSError:
                    continue
                if d not in seen_sha:
                    seen_sha.add(d)
                    metallibs.append(mp)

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
            b"air-to-nir-v36" in pack_raw
            and b"air-to-nir-v35" not in pack_raw
            and b"air-to-nir-v34" not in pack_raw
        ), "Expected air-to-nir-v36 (and zero stale air-to-nir-v35/v34) in air-cache.nmpack!"
        entry_count = struct.unpack_from("<I", pack_raw, 8)[0]
        assert entry_count > 300, f"Expected > 300 packed shaders in air-cache.nmpack, got {entry_count}!"
        return entry_count, len(pack_raw), hashlib.sha256(pack_raw).hexdigest()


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
) -> tuple[Path, int]:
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

    # 1. Build Rust libnative_metal_v2_ffi.a for arm64e-apple-darwin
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
            "-fstack-protector-strong", "-std=c++20", "-fobjc-arc", "-Wno-deprecated-declarations", "-DNDEBUG",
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
    assert b"Qualcomm Adreno 740 (NativeMetal V2)" not in v2_raw, "Forbidden '(NativeMetal V2)' suffix in V2!"
    assert b"CASetDebugValue" not in v2_raw, "Forbidden CASetDebugValue float/double ABI hazard in V2!"
    assert b"CA_DISPLAY_EDR_HEADROOM" not in v2_raw, "Forbidden CA_DISPLAY_EDR_HEADROOM env string in V2!"
    assert b"com.apple.metal" in v2_raw, "Missing Seatbelt com.apple.metal cache path in V2!"
    assert b"/private/var/tmp/NativeAdrenoMetal.cache/air-v3" in v2_raw, "Missing shared air-v3 cache path in V2!"
    assert b"CAWindowServerDisplay" in v2_raw, "Missing CAWindowServerDisplay swizzle in V2!"
    assert b"SDRBrightness\x00" in v2_raw and b"setSDRBrightness:\x00" in v2_raw, (
        "Missing CAWindowServerDisplay -SDRBrightness / -setSDRBrightness: swizzle in V2!"
    )
    assert (
        b"air-to-nir-v36" in v2_raw
        and b"air-to-nir-v35" not in v2_raw
        and b"air-to-nir-v34" not in v2_raw
    ), "Expected bumped air-to-nir-v36 (and zero stale air-to-nir-v35/v34) in V2!"
    assert b"air.amplification_id" in v2_raw and b"air.amplification_count" in v2_raw, (
        "Missing Weather VFX air.amplification_id/count support in V2!"
    )
    assert b"air.abs_diff.s." in v2_raw and b"air.abs_diff.u." in v2_raw, (
        "Missing #73 VideoProcessing air.abs_diff lowering in V2!"
    )
    assert b"FPMTLMetricsServiceInternal" in v2_raw, "Missing surgical PR #71 FramePacing HUD support in V2!"
    assert b"/tmp/nm_prof_trigger" not in v2_raw, "Forbidden /tmp/nm_prof_trigger profiler hazard in V2!"

    # 5. Build Contents/Resources/air-cache.nmpack (NMAIRPK1, TIER2_ARGBUF=1, SINGLE_SAMPLE=0, air-to-nir-v36, > 300 shaders)
    airpack_path = res_dir / "air-cache.nmpack"
    pk_cnt, pk_sz, pk_sha = build_air_cache_nmpack(
        native_metal=native_metal,
        mesa_dir=mesa_dir,
        mesa_host_bld=mesa_host_bld,
        mesa_host_libs=mesa_host_libs,
        sdk_path=sdk_path,
        out_pack=airpack_path,
        env=plugin_env,
    )
    print(f"Built V2 air-cache.nmpack: {pk_cnt} shaders ({pk_sz} B, sha256={pk_sha})", flush=True)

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
    return bundle, pk_cnt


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
    wn_obj = ws / "_Wn8030_v47_test.o"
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

    nvt_obj = ws / "_NvtTouchCore_v47_test.o"
    bm_obj = ws / "_ShengBattmgr_v47_test.o"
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

    host_cc_sh = ws / "_v47_host_cc.sh"
    host_cxx_sh = ws / "_v47_host_cxx.sh"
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

    unit_cpp = ci_dir / "v47_unit_test.cpp"
    if unit_cpp.is_file():
        unit_bin = ws / "_v47_unit_test_bin"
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

    # AdrenoMetal PR #87 NBFunctionConstant : MTLFunctionConstant Metal ABI host test
    v1_fe = (unixnu / "drivers/AdrenoMetal/NativeBridgeMetalFrontend.mm").read_text("utf-8")
    fc_start = v1_fe.index("@interface NBFunctionConstant :")
    fc_end = v1_fe.index("@end", v1_fe.index("@implementation NBFunctionConstant", fc_start)) + len("@end")
    with tempfile.TemporaryDirectory(prefix="nm_v47_fc_test_") as td_fc:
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

    # NativeMetal pm4-a740 + V47 GMEM/B2T 2-stage A740 CCU drain + no ccu_saved ASan/UBSan host tests
    pm4_dir = native_metal / "cpp/pm4-a740"
    with tempfile.TemporaryDirectory(prefix="nm_v47_pm4_test_") as td:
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

        nm_v47_host_cpp = ci_dir / "v47_nativemetal_host_test.cpp"
        if nm_v47_host_cpp.is_file():
            nm_v47_bin = td_path / "v47_nativemetal_host_test"
            run([*pm4_common_cmd, nm_v47_host_cpp, "-o", nm_v47_bin], env=env)
            run([nm_v47_bin], env=asan_env)

    for tb in tmp_bins:
        tb.unlink(missing_ok=True)


def main() -> int:
    ws = Path.cwd().resolve()
    ci_dir = ws / "repo/ci-v47"
    unixnu = ws / "UniXNU"
    sheng = ws / "UniXNU-sheng"
    native_metal = ws / "NativeMetal"
    sm8550 = ws / "Sm8550Platform-2dc650ca"
    uefi_font = ws / "uefi-font"
    shim_bin = ws / "shim-bin"
    stage_out = ws / "v47-stage-out"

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

    # 1. Apply ci-v47/overlay across UniXNU, UniXNU-sheng, and NativeMetal
    manifest = json.loads((ci_dir / "overlay-manifest.json").read_text(encoding="utf-8"))
    assert len(manifest["files"]) == EXPECTED_V47_OVERLAY_FILE_COUNT, (
        f"Expected {EXPECTED_V47_OVERLAY_FILE_COUNT} V47 overlay files, got {len(manifest['files'])}"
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
        "UniXNU/drivers/RamBlock/NativeRamBlock.cpp",
        "UniXNU-sheng/package/ShengAudioService.cpp",
        "NativeMetal/cpp/air-to-nir/src/bitcode_reader.cpp",
        "NativeMetal/cpp/air-to-nir/src/mtlb_parser.cpp",
        "NativeMetal/cpp/air-to-nir/tests/test_air_v6_unit.cpp",
    ):
        assert req_rel in manifest["files"], f"Missing required V47 overlay file in manifest: {req_rel}"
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
    print(f"Applied & verified {len(manifest['files'])} V47 overlay files + {len(policy_blobs)} policy headers", flush=True)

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
    assert len(patch_order) == EXPECTED_XNU_PATCH_COUNT_V47, (
        f"Expected {EXPECTED_XNU_PATCH_COUNT_V47} XNU patches in V47 plan, got {len(patch_order)}"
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

    # 4. Build NativeAdrenoMetalV2.bundle + NMAIRPK1 air-cache.nmpack (TIER2_ARGBUF=1, SINGLE_SAMPLE=0, air-to-nir-v36, > 300 shaders) FIRST
    v2_build_dir = tree / "build/adreno-metal-v2-plugin-macos27"
    v2_bundle, v2_airpack_cnt = build_native_adreno_metal_v2_bundle(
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

    # Disassembly & binary verification gates (V47 + V46 + V45 + V44 + V43 + V42 + V41 + V40 + V39 + V31)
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

    # V47 specific kernel binary gates:
    assert b"gpu-owned-coherent=0" in kraw, "Missing gpu-owned-coherent=0 built-in default in V47 kernel.macho!"
    assert b"gpu-owned-coherent=1" not in kraw, "Forbidden gpu-owned-coherent=1 built-in string in V47 kernel.macho!"
    assert b"/usr/libexec/locationd\x00" in kraw and b"OS_ACTIVITY_MODE=off\x00" in kraw, (
        "Missing UniXNU #366 locationd OS_ACTIVITY_MODE=off deadlock cure in V47 kernel.macho!"
    )
    assert b"legacy-hw-color\x00" in kraw, "Missing GopFramebuffer #15 legacy-hw-color gate in V47 kernel.macho!"
    assert b"wifi-net: ignore stale link lost during disconnect/join: reason %d" in kraw, (
        "Missing V47 Wi-Fi link_lost disconnect/join guard in V47 kernel.macho!"
    )

    # Preserved V46 specific kernel binary gates (Multitouch Trackpad #10+#355+#179, ShengUfs #15, rw-coherent)
    assert b"com.apple.driver.AppleTopCaseDriverV2" in kraw, "Missing prelinked AppleTopCaseDriverV2 in V47 kernel.macho!"
    assert b"ShengTrackpadCover" in kraw, "Missing ShengTrackpadCover IOHIDDevice in V47 kernel.macho!"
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
    assert prelink_meta is not None, "Missing __PRELINK_INFO segment in V47 kernel.macho!"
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
    assert b"wifi-dma-wc" in kraw, "Missing ShengUfs #15 wifi-dma-wc boot-arg gate in V47 kernel.macho!"
    assert b"gpu-import-rw-coherent" in kraw, "Missing gpu-import-rw-coherent boot-arg parser in V47 kernel.macho!"

    # Preserved V45..V20 kernel binary gates
    assert b"[power] platform handler " in kraw
    assert b"CA_DISPLAY_EDR_HEADROOM" not in kraw
    assert b"CA_FP16_MIN_HEADROOM=1e30\x00" in kraw
    assert b"CA_ALLOW_EDR_MIRRORING=0\x00" in kraw
    assert b"CA_DISABLE_FRAMEBUFFER_COMPRESSION=1\x00" in kraw
    assert b"CA_FORCE_TRIPLE_BUFFERED_LATENCY=1\x00" in kraw
    assert b"/private/var/tmp/NativeAdrenoMetal.cache/air-v3\x00" in kraw
    assert EXPECTED_EXEC_ENV_V47 in kraw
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
        "schema": "sheng-ci-stage-v47-verify-v1",
        "sdk_version": sdk_ver,
        "rustc_version": rustc_ver,
        "kernel_banners": banners,
        "boot_args": boot_args,
        "xnu_patch_count": len(patch_order),
        "v2_airpack_shader_count": v2_airpack_cnt,
        "air_to_nir_version": "air-to-nir-v36",
        "initialize_screen_bzero_calls": len(bzero_calls),
        **bool_gates,
        "gpu_build_json_ci": gb_doc,
        "files": sums,
    }
    (stage_out / "ci-verify.json").write_text(json.dumps(ci_verify, indent=2) + "\n", encoding="utf-8", newline="\n")

    tar_plain = ws / "v47-ci-stage.tar.gz"
    tar_enc = ws / "v47-ci-stage.tar.gz.enc"
    with tarfile.open(tar_plain, "w:gz") as tf:
        tf.add(stage_out, arcname="v47-stage")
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
        "air_to_nir_version": "air-to-nir-v36",
        "xnu_patch_count": len(patch_order),
        "plugin_exe_ci_sha256": sums["plugin/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"]["sha256"],
        "metal_source_sha256": gb_doc["metal_source_sha256"],
        "runtime_id": gb_doc["runtime"],
        "turnip_uuid": gb_doc["turnip_uuid"],
        **bool_gates,
    }
    (ws / "v47-ci-meta.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8", newline="\n")
    assert v2_bundle.is_dir()
    print("=== V47 CI BUILD & ENCRYPTED ARCHIVE COMPLETE ===", flush=True)
    print(json.dumps(meta, indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
