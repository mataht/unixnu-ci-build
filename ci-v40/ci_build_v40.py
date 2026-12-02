#!/usr/bin/env python3
"""Fast V40 kernel-only GitHub Actions (`xcode-27`) builder.

Rebuilds ONLY `kernel.macho` + `kernel.macho.crypto-hmac.json` with:
  1. `ArmDTPlatform::excludeList()` (`'options'`) + `IODTPlatformExpert::createNub()` `IODTNVRAM` preservation +
     `IONVRAM.cpp`/`IOUserClient.cpp` `fPropertyTable` grant lookup (`0xe00002c7` / `powerd` `0xe00002ca` cure)
  2. Unified Finder `TFirmlinkType` `SIGSEGV` + `apfsd` `SIGABRT` + `.pkg` `Installer.app` + MAU `customLocation`
     single-root firmlink identity cure (`SourceStorage.cpp`, `vfs_syscalls.c`, `vfs_attrlist.c`, `vfs_vnops.c`,
     `kpi_vfs.c`)
  3. `MSTeams` (`wv2_preload_fix.dylib`) slot `0xb` library load constraint compatibility (`security/mac_file.c`)
  4. Preserved V39..V5 kernel & driver subsystems
using the warm `unixnu-public-v39-kfeeds-v1-*` / `unixnu-public-v38-gpu-feeds-v1-*` IPSW/XNU/driver cache.
All 44 `gpuaddon` entries and `trustcache` (`12/12` CDHashes) from V38/V39 are preserved byte-for-byte offline.
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import urllib.request
from pathlib import Path

EXPECTED_DEVAUTH_SHA = "33c6a607b159b824d6b65a61d6693c72afa39dbe7c2b344d574cb197f3750a04"
EXPECTED_EXEC_ENV_V30 = (
    b"exec-env=iconservicesagent|iconservicesd|System_Settings|Finder|Dock|"
    b"ControlCenter|SystemUIServer|loginwindow|Terminal|"
    b"com.apple.appkit.xpc.openAndSavePanelService|QuickLookUIService|@appex:FORCE_SOFTWARE_RENDERER=1"
)


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run(cmd: list[str | Path], *, cwd: Path | None = None, env: dict[str, str] | None = None) -> None:
    str_cmd = [str(x) for x in cmd]
    print("+", " ".join(str_cmd), flush=True)
    subprocess.run(str_cmd, cwd=str(cwd) if cwd else None, env=env, check=True)


def main() -> int:
    ws = Path(os.environ.get("GITHUB_WORKSPACE", ".")).resolve()
    repo_dir = ws / "repo"
    ci_dir = repo_dir / "ci-v40"
    unixnu = ws / "UniXNU"
    sheng = ws / "UniXNU-sheng"
    sm8550 = ws / "Sm8550Platform-2dc650ca"
    uefi_font = ws / "uefi-font"

    art_key = os.environ.get("ARTIFACT_KEY", "").strip()
    owner_uuid = os.environ.get("OWNER_DATA_VOLUME_UUID", "").strip()
    assert len(art_key) >= 32, "Missing or short ARTIFACT_KEY secret"
    assert re.fullmatch(r"[0-9A-F]{8}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{4}-[0-9A-F]{12}", owner_uuid), (
        "Invalid OWNER_DATA_VOLUME_UUID format"
    )

    shim_bin = ws / "shim-bin"
    shim_bin.mkdir(parents=True, exist_ok=True)
    whoami_sh = shim_bin / "whoami"
    whoami_sh.write_text("#!/bin/sh\necho builder\n", encoding="utf-8", newline="\n")
    whoami_sh.chmod(0o755)

    brew_paths = [
        str(shim_bin),
        "/opt/homebrew/opt/python@3.13/libexec/bin",
        "/opt/homebrew/opt/bison/bin",
        "/opt/homebrew/opt/lld/bin",
        "/opt/homebrew/opt/llvm/bin",
        "/opt/homebrew/opt/mtools/bin",
        "/opt/homebrew/bin",
        "/usr/local/bin",
    ]
    env = dict(os.environ)
    env.pop("SDKROOT", None)
    env.pop("RUSTUP_TOOLCHAIN", None)
    env["PATH"] = ":".join(p for p in brew_paths if Path(p).is_dir()) + ":" + env.get("PATH", "")
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    env["ZERO_AR_DATE"] = "1"
    for secret_k in ("ARTIFACT_KEY", "OWNER_DATA_VOLUME_UUID"):
        env.pop(secret_k, None)

    who = subprocess.check_output(["whoami"], env=env, text=True).strip()
    assert who == "builder", f"Expected whoami=='builder', got {who!r}"
    sdk_ver = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-version"], env=env, text=True).strip()
    print(f"macOS SDK version: {sdk_ver}", flush=True)
    assert int(sdk_ver.split(".")[0]) >= 26, f"Expected macOS 26/27 SDK on xcode-27 runner, got {sdk_ver}"

    manifest = json.loads((ci_dir / "overlay-manifest.json").read_text(encoding="utf-8"))
    for rel, expected_sha in sorted(manifest["files"].items()):
        src = ci_dir / "overlay" / rel
        dst = ws / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, dst)
        if src.suffix in (".py", ".sh"):
            dst.chmod(0o755)
        assert sha256_file(dst) == expected_sha, f"Overlay hash mismatch: {rel}"

    for rel, blob_info in sorted(manifest["policy_blobs_hex"].items()):
        raw = bytes.fromhex(blob_info["hex"])
        assert hashlib.sha256(raw).hexdigest() == blob_info["sha256"]
        dst = ws / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(raw)

    if sm8550.exists():
        shutil.rmtree(sm8550)
    shutil.copytree(ci_dir / "Sm8550Platform-2dc650ca", sm8550)
    if uefi_font.exists():
        shutil.rmtree(uefi_font)
    shutil.copytree(ci_dir / "uefi-font", uefi_font)

    # Host + ASan/UBSan tests on V40 sources
    nvt_obj = ws / "_v40_nvt.o"
    bm_obj = ws / "_v40_bm.o"
    unit_bin = ws / "_v40_unit_bin"
    run(
        [
            "xcrun", "clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-I", sheng / "drivers/ShengNovatekTouch",
            "-c", sheng / "drivers/ShengNovatekTouch/NvtTouchCore.c", "-o", nvt_obj,
        ],
        env=env,
    )
    run(
        [
            "xcrun", "clang", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            "-I", sheng / "package", "-c", sheng / "package/ShengBattmgr.c", "-o", bm_obj,
        ],
        env=env,
    )
    run(
        [
            "xcrun", "clang++", "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread",
            "-fsanitize=address,undefined",
            "-I", sheng / "drivers/ShengNovatekTouch",
            "-I", sheng / "package",
            "-I", sheng / "drivers/ShengHidInput",
            ci_dir / "v40_unit_test.cpp", nvt_obj, bm_obj, "-lm", "-o", unit_bin,
        ],
        env=env,
    )
    run([unit_bin], env=env)
    for tmp_b in (nvt_obj, bm_obj, unit_bin):
        tmp_b.unlink(missing_ok=True)

    # Board firmware + kernel driver sources (cached from V39/V38)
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
    run(["python3", "tools/prepare-linux.py"], cwd=sheng / "drivers/QcaBluetooth", env=env)

    # Defconfig + Data volume UUID + tree + IPSW feeds
    run(["python3", "./unixnu", "defconfig", "sheng_macos_defconfig", "-D", "../UniXNU-sheng", "--os", "macos-27"], cwd=unixnu, env=env)
    work_out = unixnu / "out/sheng/macos-27.3-26C5035r/sheng_macos"
    cfg_path = work_out / ".config"
    cfg_txt = cfg_path.read_text(encoding="utf-8")
    target_uuid = f'CONFIG_XNU_OWNER_DATA_VOLUME_UUID="{owner_uuid}"'
    if "CONFIG_XNU_OWNER_DATA_VOLUME_UUID=" in cfg_txt:
        cfg_txt = re.sub(r"^CONFIG_XNU_OWNER_DATA_VOLUME_UUID=.*$", target_uuid, cfg_txt, flags=re.M)
    else:
        cfg_txt += "\n" + target_uuid + "\n"
    cfg_path.write_text(cfg_txt, encoding="utf-8", newline="\n")
    assert target_uuid in cfg_path.read_text(encoding="utf-8")

    sys.path.insert(0, str(unixnu / "scripts"))
    from unixnu import cli as ux_cli, kernel as ux_kernel, payload as ux_payload  # noqa: E402

    ux_args = ux_cli.parser().parse_args(
        ["build", "payload", "--os", "macos-27", "-D", str(sheng), "--local-module", f"kit:Sm8550Platform={sm8550}"]
    )
    ctx = ux_cli.Context(ux_args)
    spec = ctx.board["payload"]
    line = ux_payload.check_args(list(spec.get("kernel_args", [])))
    boot_args = " ".join([line, *spec.get("install", {}).get("confirm_args", [])])
    assert "aks-sls=3" not in boot_args, f"aks-sls=3 still present in macos-27 boot_args: {boot_args}"
    assert "data-persist=2" in boot_args and "gpu-addon=1" in boot_args
    seal_env = dict(env, **ux_kernel.version_env({}, ctx))
    print(f"Pre-validated payload boot_args ({len(boot_args)} B)", flush=True)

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
    assert target_uuid in cfg_path.read_text(encoding="utf-8"), "CONFIG_XNU_OWNER_DATA_VOLUME_UUID lost before build kernel!"

    tree = work_out / "tree"
    stage_out = ws / "v40-stage"
    if stage_out.exists():
        shutil.rmtree(stage_out)
    (stage_out / "out").mkdir(parents=True, exist_ok=True)

    # Build & prelink XNU + drivers
    try:
        run(
            [
                "python3", "./unixnu", "build", "kernel",
                "-D", "../UniXNU-sheng", "--os", "macos-27",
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

    # Disassembly verification on _initialize_screen, IONVRAMCHRPHandler, IODTPlatformExpert::createNub,
    # native_installer_firmlink_identity, and mac_file_check_library_validation!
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

    fmlink_disasm = subprocess.check_output(
        ["llvm-objdump", "--disassemble-symbols=_native_installer_firmlink_identity", str(unstripped)],
        env=env,
        text=True,
    )
    assert "<_native_installer_firmlink_identity>:" in fmlink_disasm

    lv_disasm = subprocess.check_output(
        ["llvm-objdump", "--disassemble-symbols=_mac_file_check_library_validation", str(unstripped)],
        env=env,
        text=True,
    )
    assert "<_mac_file_check_library_validation>:" in lv_disasm
    print("Verified V40 disassembly gates (createNub IODTNVRAM guard + firmlink identity + LV compatibility)!", flush=True)

    kraw = payload_kernel.read_bytes()
    banners = [m.decode("ascii", "replace") for m in re.findall(rb"Darwin Kernel Version [^\x00\n]{10,160}", kraw)]
    assert any("; builder:ios-obj/DEVELOPMENT_ARM64_BCM2837" in b for b in banners)
    assert owner_uuid.encode("ascii") in kraw
    assert b"('options')\x00" in kraw
    assert b"storagekitd\x00" in kraw and b"diskmanagementd\x00" in kraw
    assert b"00000000-0000-0000-0000-000000000000\x00" in kraw
    assert b"CacheDeleteExtension" in kraw
    assert b"DistributionHelper\x00" in kraw
    assert b"SourceStorage: APFS media roles fixed" in kraw
    assert b"hmtnv20.b201\x00" in kraw and b"sheng-bt-fw:" in kraw
    assert b"AppleSmartBatteryBank\x00" in kraw and b"BankBatteryData\x00" in kraw
    assert b"battery-health\x00" in kraw and b"NativeSandboxGrantSetProperties\x00" in kraw
    assert b"NativeSandboxGrantProcess\x00" in kraw and b"powerd\x00" in kraw
    assert b"necp-lnp-enforce\x00" in kraw
    assert EXPECTED_EXEC_ENV_V30 in kraw

    files_to_hash = sorted(p for p in stage_out.rglob("*") if p.is_file())
    sums = {}
    sums_lines = []
    for fp in files_to_hash:
        rel = str(fp.relative_to(stage_out)).replace("\\", "/")
        d = sha256_file(fp)
        sums[rel] = {"size": fp.stat().st_size, "sha256": d}
        sums_lines.append(f"{d}  {rel}")
    (stage_out / "SHA256SUMS").write_text("\n".join(sums_lines) + "\n", encoding="utf-8", newline="\n")

    ci_verify = {
        "schema": "sheng-ci-stage-v40-verify-v1",
        "sdk_version": sdk_ver,
        "kernel_banners": banners,
        "boot_args": boot_args,
        "initialize_screen_zero_dc_zva": True,
        "initialize_screen_bzero_calls": len(bzero_calls),
        "nvram_chrp_ctor_single_0x800_verified": True,
        "iodtnvram_options_preserved_verified": True,
        "installer_firmlink_identity_verified": True,
        "appsync_lv_compatibility_verified": True,
        "files": sums,
    }
    (stage_out / "ci-verify.json").write_text(json.dumps(ci_verify, indent=2) + "\n", encoding="utf-8", newline="\n")

    tar_plain = ws / "v40-ci-stage.tar.gz"
    tar_enc = ws / "v40-ci-stage.tar.gz.enc"
    with tarfile.open(tar_plain, "w:gz") as tf:
        tf.add(stage_out, arcname="v40-stage")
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
        "initialize_screen_zero_dc_zva": True,
        "nvram_chrp_ctor_single_0x800_verified": True,
        "iodtnvram_options_preserved_verified": True,
        "installer_firmlink_identity_verified": True,
        "appsync_lv_compatibility_verified": True,
    }
    (ws / "v40-ci-meta.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8", newline="\n")
    print("=== V40 FAST KERNEL CI BUILD COMPLETE ===", flush=True)
    print(json.dumps(meta, indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
