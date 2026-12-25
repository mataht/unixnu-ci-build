#!/usr/bin/env python3
"""Pack a directory tree of .nmir3 shader cache blobs into a single sorted NMAIRPK1 file."""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import struct
import sys
from pathlib import Path

NMAC_MAGIC = 0x43414D4E
PACK_MAGIC = b"NMAIRPK1"
K_PACK_MAX_ENTRIES = 1 << 20
K_MAX_CACHE_FILE_BYTES = 64 * 1024 * 1024
K_PACK_MAX_FILE_BYTES = 256 * 1024 * 1024
NMAC_REFL_SCALAR_BYTES = 404


def _strip_llvm_num_suffix_cstr64(raw64: bytes) -> bytes:
    cstr = raw64.split(b"\x00", 1)[0]
    dot = cstr.rfind(b".")
    if 0 < dot < len(cstr) - 1 and cstr[dot + 1 :].isdigit():
        cstr = cstr[:dot]
    return cstr.ljust(64, b"\x00")


def portable_semantic_payload(blob: bytes) -> bytes:
    if len(blob) < 128 + NMAC_REFL_SCALAR_BYTES:
        return blob[128:]
    (
        magic,
        _fmt_ver,
        _cabi_ver,
        _chip,
        payload_bytes,
        rev_len,
        ir3_len,
        n_bind,
        n_in,
        n_out,
        n_fc,
        n_ubo,
        n_ismp,
        n_imm,
        rsv0,
        rsv1,
    ) = struct.unpack_from("<16I", blob, 0)
    bind_sz = n_bind * 104
    in_sz = n_in * 108
    out_sz = n_out * 108
    fc_sz = n_fc * 80
    ubo_sz = n_ubo * 24
    ismp_sz = n_ismp * 136
    imm_sz = n_imm * 4
    expected_payload = (
        rev_len + NMAC_REFL_SCALAR_BYTES + ir3_len
        + bind_sz + in_sz + out_sz + fc_sz + ubo_sz + ismp_sz + imm_sz
    )
    if (
        magic != NMAC_MAGIC
        or rsv0 != 0
        or rsv1 != 0
        or ir3_len == 0
        or payload_bytes != len(blob) - 128
        or payload_bytes != expected_payload
    ):
        return blob[128:]
    out = bytearray()
    bind_off = 128 + rev_len + NMAC_REFL_SCALAR_BYTES + ir3_len
    out += blob[128:bind_off]
    cur = bind_off
    for _ in range(n_bind):
        rec = blob[cur : cur + 104]
        b_kind = struct.unpack_from("<I", rec, 0)[0]
        if b_kind == 6:
            out += rec[:40]
            out += _strip_llvm_num_suffix_cstr64(rec[40:104])
        else:
            out += rec
        cur += 104
    io_end = cur + in_sz + out_sz
    out += blob[cur:io_end]
    ubo_off = io_end + fc_sz
    ismp_off = ubo_off + ubo_sz
    out += blob[ubo_off:ismp_off]
    cur = ismp_off
    for _ in range(n_ismp):
        rec = blob[cur : cur + 136]
        out += rec[:72]
        out += _strip_llvm_num_suffix_cstr64(rec[72:136])
        cur += 136
    out += blob[cur : cur + imm_sz]
    return bytes(out)


def pack_dir(stage_dir: Path, out_path: Path) -> tuple[int, int, str]:
    blobs: list[bytes] = []
    exact_to_idx: dict[bytes, int] = {}
    key_to_idx: dict[bytes, int] = {}
    for p in sorted(stage_dir.rglob("*.nmir3")):
        if not p.is_file():
            continue
        blob = p.read_bytes()
        if len(blob) < 128 or len(blob) > K_MAX_CACHE_FILE_BYTES:
            raise ValueError(f"Out-of-range .nmir3 entry: {p} ({len(blob)} bytes)")
        magic = struct.unpack_from("<I", blob, 0)[0]
        if magic != NMAC_MAGIC:
            raise ValueError(f"Bad NMAC magic in {p}: 0x{magic:08x}")
        key = blob[64:96]
        if key in exact_to_idx:
            if blobs[exact_to_idx[key]] != blob:
                raise ValueError(f"Conflicting duplicate key for {p}")
            continue
        bidx = len(blobs)
        blobs.append(blob)
        exact_to_idx[key] = bidx
        key_to_idx[key] = bidx

    alias_files = sorted(stage_dir.glob(".portable_aliases*.jsonl"))
    extra_alias = stage_dir / "portable_keys.jsonl"
    if extra_alias.is_file():
        alias_files.append(extra_alias)
    for af in alias_files:
        if not af.is_file():
            continue
        for raw_line in af.read_text("utf-8").splitlines():
            line = raw_line.strip()
            if not line:
                continue
            rec_doc = json.loads(line)
            p_hex = str(rec_doc.get("portable", "")).strip().lower()
            e_hex = str(rec_doc.get("exact", "")).strip().lower()
            if len(p_hex) != 64 or len(e_hex) != 64:
                raise ValueError(f"Invalid hex key length in {af}")
            p_bytes = bytes.fromhex(p_hex)
            e_bytes = bytes.fromhex(e_hex)
            if e_bytes not in exact_to_idx:
                continue
            target_idx = exact_to_idx[e_bytes]
            if p_bytes not in key_to_idx:
                key_to_idx[p_bytes] = target_idx
            elif key_to_idx[p_bytes] != target_idx:
                if portable_semantic_payload(blobs[key_to_idx[p_bytes]]) != portable_semantic_payload(blobs[target_idx]):
                    raise ValueError(f"Conflicting IR3 payload for portable key {p_hex} in {af}")

    keys = sorted(key_to_idx.keys())
    count = len(keys)
    if len(blobs) == 0 or count == 0 or count > K_PACK_MAX_ENTRIES:
        raise ValueError(f"Invalid .nmir3 entry count {count} under {stage_dir} (max {K_PACK_MAX_ENTRIES})")

    table_end = 16 + count * 48
    blob_offsets: list[int] = []
    cur_offset = table_end
    for blob in blobs:
        blob_offsets.append(cur_offset)
        cur_offset += len(blob)
    total_bytes = cur_offset
    if total_bytes > K_PACK_MAX_FILE_BYTES:
        raise ValueError(f"Pack size {total_bytes} exceeds limit {K_PACK_MAX_FILE_BYTES}")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_path.with_suffix(out_path.suffix + f".tmp.{os.getpid()}")
    h = hashlib.sha256()
    with tmp_path.open("wb") as f:
        hdr = PACK_MAGIC + struct.pack("<II", count, 0)
        f.write(hdr)
        h.update(hdr)
        for key in keys:
            bidx = key_to_idx[key]
            sz = len(blobs[bidx])
            rec = key + struct.pack("<QQ", blob_offsets[bidx], sz)
            f.write(rec)
            h.update(rec)
        for blob in blobs:
            f.write(blob)
            h.update(blob)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp_path, out_path)
    return count, out_path.stat().st_size, h.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--stage-dir", type=Path, required=True)
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()
    count, size, sha = pack_dir(args.stage_dir, args.out)
    print(f"Packed {count} .nmir3 shaders -> {args.out} ({size / (1024 * 1024):.2f} MiB, sha256={sha})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
