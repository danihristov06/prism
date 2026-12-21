#!/usr/bin/env python3
"""Deterministic ~48 MB multi-category benchmark corpus generator and runner for PRISM."""

import argparse
import hashlib
import json
import os
import random
import shutil
import sqlite3
import struct
import subprocess
import tempfile
import time
import zlib
from pathlib import Path


def sha256_tree(root: Path) -> dict[str, str]:
    """Return {relative_posix_path: sha256_hex} for all files under root."""
    hashes: dict[str, str] = {}
    for dirpath, _, filenames in os.walk(root):
        for fn in filenames:
            p = Path(dirpath) / fn
            rel = p.relative_to(root).as_posix()
            h = hashlib.sha256()
            with open(p, "rb") as f:
                while True:
                    chunk = f.read(1024 * 1024)
                    if not chunk:
                        break
                    h.update(chunk)
            hashes[rel] = h.hexdigest()
    return hashes


def gen_repo_source(base: Path, target_bytes: int = 8 * 1024 * 1024) -> int:
    """Generate deterministic JS, C++, and Rust source files."""
    d = base / "repo_src"
    d.mkdir(parents=True, exist_ok=True)
    written = 0
    rng = random.Random(101)

    cpp_tpl = """#include <cstdint>
#include <vector>
#include <string>

namespace prism::bench_{idx} {{
struct Node_{idx} {{
    uint64_t key;
    uint32_t value;
    uint32_t flags;
}};

uint64_t process_batch_{idx}(const std::vector<Node_{idx}>& nodes, uint64_t seed) {{
    uint64_t acc = seed ^ 0x9e3779b97f4a7c15ULL;
    for (size_t i = 0; i < nodes.size(); ++i) {{
        acc = (acc * 6364136223846793005ULL + nodes[i].key) ^ (nodes[i].value << (i & 15));
        if ((nodes[i].flags & 0x3) == 1) {{
            acc ^= acc >> 29;
        }}
    }}
    return acc;
}}
}} // namespace prism::bench_{idx}
"""
    js_tpl = """export function computeDigest_{idx}(items, salt = {salt}) {{
  let hash = salt >>> 0;
  for (let i = 0; i < items.length; i++) {{
    const item = items[i];
    hash = Math.imul(hash ^ item.id, 0x85ebca6b) >>> 0;
    hash = (hash ^ (hash >>> 13)) >>> 0;
  }}
  return hash.toString(16).padStart(8, '0');
}}
"""
    rs_tpl = """pub struct Packet_{idx} {{
    pub seq: u64,
    pub len: u32,
    pub kind: u8,
}}

pub fn checksum_{idx}(pkts: &[Packet_{idx}]) -> u64 {{
    let mut h: u64 = 0xcbf29ce484222325;
    for p in pkts {{
        h ^= p.seq.wrapping_add(p.len as u64);
        h = h.wrapping_mul(0x100000001b3);
        h ^= p.kind as u64;
    }}
    h
}}
"""
    idx = 0
    while written < target_bytes:
        cpp_chunk = "".join(cpp_tpl.format(idx=idx * 10 + j) for j in range(40))
        js_chunk = "".join(js_tpl.format(idx=idx * 10 + j, salt=rng.randint(1, 999999)) for j in range(40))
        rs_chunk = "".join(rs_tpl.format(idx=idx * 10 + j) for j in range(40))
        for ext, content in [("cpp", cpp_chunk), ("js", js_chunk), ("rs", rs_chunk)]:
            p = d / f"module_{idx:03d}.{ext}"
            data = content.encode("utf-8")
            p.write_bytes(data)
            written += len(data)
        idx += 1
    return written


def gen_executables(base: Path, target_bytes: int = 8 * 1024 * 1024) -> int:
    """Generate deterministic PE/DLL-like binaries with x86-64 code-like patterns."""
    d = base / "executables"
    d.mkdir(parents=True, exist_ok=True)
    written = 0
    rng = random.Random(202)
    # Common x86-64 prologues/epilogues/call/jmp patterns
    opcodes = [
        b"\x48\x89\x5c\x24\x08\x48\x89\x74\x24\x10\x57\x48\x83\xec\x20",
        b"\x48\x8b\x05\x10\x00\x00\x00\x48\x85\xc0\x74\x08\xff\xd0",
        b"\xe8\x00\x00\x00\x00\x48\x83\xc4\x20\x5f\xc3\xcc\xcc\xcc\xcc",
        b"\x48\x89\x4c\x24\x08\x48\x83\xec\x28\x48\x8b\x44\x24\x30\xc3",
    ]
    for i in range(4):
        buf = bytearray(b"MZ" + b"\x90" * 58 + struct.pack("<I", 64) + b"PE\x00\x00")
        buf.extend(b"\x64\x86\x04\x00" + b"\x00" * 20)
        size = target_bytes // 4
        while len(buf) < size:
            if rng.random() < 0.7:
                pat = bytearray(rng.choice(opcodes))
                # Vary relative offsets deterministically
                if len(pat) >= 7:
                    pat[3] = rng.randint(0, 255)
                buf.extend(pat)
            else:
                buf.extend(struct.pack("<Q", rng.getrandbits(64)))
        p = d / f"engine_part_{i}.dll"
        p.write_bytes(bytes(buf[:size]))
        written += size
    return written


def gen_structured(base: Path, target_bytes: int = 8 * 1024 * 1024) -> int:
    """Generate deterministic JSON, CSV, and SQLite database."""
    d = base / "structured"
    d.mkdir(parents=True, exist_ok=True)
    written = 0
    rng = random.Random(303)

    # JSON (~3 MB)
    records = []
    for i in range(18000):
        records.append({
            "id": i,
            "user": f"user_{i % 500:04d}",
            "region": rng.choice(["us-east", "us-west", "eu-central", "ap-south"]),
            "score": round(rng.uniform(0.0, 100.0), 3),
            "active": (i % 3) != 0,
        })
    json_bytes = json.dumps(records, separators=(",", ":")).encode("utf-8")
    (d / "telemetry.json").write_bytes(json_bytes)
    written += len(json_bytes)

    # CSV (~2.5 MB)
    csv_lines = ["timestamp,sensor_id,temp_c,pressure_kpa,status\n"]
    for i in range(55000):
        csv_lines.append(
            f"2026-12-18T{i % 24:02d}:{i % 60:02d}:00Z,S{i % 200:03d},{20.0 + (i % 30) * 0.25:.2f},{101.3 + (i % 10) * 0.1:.2f},OK\n"
        )
    csv_bytes = "".join(csv_lines).encode("utf-8")
    (d / "sensors.csv").write_bytes(csv_bytes)
    written += len(csv_bytes)

    # SQLite (~2.5+ MB)
    db_path = d / "catalog.sqlite"
    if db_path.exists():
        db_path.unlink()
    conn = sqlite3.connect(str(db_path))
    cur = conn.cursor()
    cur.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, sku TEXT, category TEXT, price REAL, payload TEXT)")
    rows = [
        (i, f"SKU-{i:06d}", f"CAT-{i % 25:02d}", (i % 500) * 1.25, f"item-description-block-{i % 100:03d}-std")
        for i in range(32000)
    ]
    cur.executemany("INSERT INTO items VALUES (?, ?, ?, ?, ?)", rows)
    conn.commit()
    conn.close()
    written += db_path.stat().st_size
    return written


def gen_embedded_zlib(base: Path, target_bytes: int = 8 * 1024 * 1024) -> int:
    """Generate deterministic PDF-like files and asset blobs with embedded zlib streams."""
    d = base / "embedded_zlib"
    d.mkdir(parents=True, exist_ok=True)
    written = 0
    rng = random.Random(404)

    for i in range(8):
        buf = bytearray(b"%PDF-1.7\n")
        for obj_id in range(1, 35):
            raw_text = (
                f"BT /F1 12 Tf 72 720 Td (Document {i} Page {obj_id} "
                + ("PRISM benchmark payload text line. " * 120)
                + ") Tj ET\n"
            ).encode("utf-8")
            z = zlib.compress(raw_text, level=6)
            header = f"{obj_id} 0 obj\n<< /Length {len(z)} /Filter /FlateDecode >>\nstream\n".encode("ascii")
            footer = b"\nendstream\nendobj\n"
            buf.extend(header)
            buf.extend(z)
            buf.extend(footer)
            if len(buf) >= target_bytes // 8:
                break
        buf.extend(b"%%EOF\n")
        p = d / f"report_{i:02d}.pdf"
        p.write_bytes(bytes(buf))
        written += len(buf)
    return written


def gen_media_arrays(base: Path, target_bytes: int = 8 * 1024 * 1024) -> int:
    """Generate deterministic DDS BC1/BC3 textures and float32 binary arrays."""
    d = base / "media_arrays"
    d.mkdir(parents=True, exist_ok=True)
    written = 0
    rng = random.Random(505)

    # DDS BC1 (DXT1) 1024x1024 -> 512 KB, 4 files = 2 MB; DDS BC3 (DXT5) 1024x1024 -> 1 MB, 2 files = 2 MB
    def make_dds(fourcc: bytes, block_size: int, w: int, h: int) -> bytes:
        hdr = bytearray(128)
        hdr[0:4] = b"DDS "
        struct.pack_into("<IIII", hdr, 4, 124, 0x1 | 0x2 | 0x4 | 0x1000, h, w)
        struct.pack_into("<I", hdr, 76, 32)
        struct.pack_into("<I", hdr, 80, 0x4)
        hdr[84:88] = fourcc
        blocks = (w // 4) * (h // 4)
        # Smoothly varying color endpoints + indices
        body = bytearray(blocks * block_size)
        for b in range(blocks):
            off = b * block_size
            c0 = (b * 13) & 0xFFFF
            c1 = (c0 ^ 0x18E3) & 0xFFFF
            if block_size == 8:
                struct.pack_into("<HHI", body, off, c0, c1, 0x55AA55AA)
            else:
                struct.pack_into("<QQ", body, off, 0xFF00FF00FF00FF00, (c0 | (c1 << 16) | (0x55AA55AA << 32)))
        return bytes(hdr) + bytes(body)

    for i in range(4):
        data = make_dds(b"DXT1", 8, 1024, 1024)
        (d / f"tex_bc1_{i}.dds").write_bytes(data)
        written += len(data)
    for i in range(2):
        data = make_dds(b"DXT5", 16, 1024, 1024)
        (d / f"tex_bc3_{i}.dds").write_bytes(data)
        written += len(data)

    # Float32 binary arrays (~4 MB)
    arr_count = (target_bytes - written) // 4
    if arr_count > 0:
        arr = bytearray(arr_count * 4)
        for i in range(arr_count):
            val = (i % 1000) * 0.001 + rng.uniform(-0.01, 0.01)
            struct.pack_into("<f", arr, i * 4, val)
        (d / "embeddings.f32").write_bytes(bytes(arr))
        written += len(arr)
    return written


def gen_incompressible(base: Path, target_bytes: int = 8 * 1024 * 1024) -> int:
    """Generate deterministic incompressible pseudo-random data."""
    d = base / "incompressible"
    d.mkdir(parents=True, exist_ok=True)
    written = 0
    chunk_size = 1024 * 1024
    num_files = target_bytes // chunk_size
    for i in range(num_files):
        buf = bytearray()
        state = hashlib.sha256(f"prism-incompressible-{i}".encode("ascii")).digest()
        while len(buf) < chunk_size:
            state = hashlib.sha256(state).digest()
            buf.extend(state)
        p = d / f"random_{i:02d}.bin"
        p.write_bytes(bytes(buf[:chunk_size]))
        written += chunk_size
    return written


def build_corpus(root: Path) -> int:
    total = 0
    total += gen_repo_source(root)
    total += gen_executables(root)
    total += gen_structured(root)
    total += gen_embedded_zlib(root)
    total += gen_media_arrays(root)
    total += gen_incompressible(root)
    return total


def run_cmd(cmd: list[str]) -> float:
    t0 = time.perf_counter()
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    dt = time.perf_counter() - t0
    if res.returncode != 0:
        raise RuntimeError(
            f"Command failed ({res.returncode}): {' '.join(cmd)}\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    return dt


def main() -> None:
    parser = argparse.ArgumentParser(description="PRISM novel multi-category benchmark")
    parser.add_argument("--exe", default="prism_prev.exe", help="Path to prism executable")
    parser.add_argument("--levels", default="1,5,9", help="Comma-separated compression levels")
    parser.add_argument("--threads", default="10,1", help="Comma-separated thread counts")
    parser.add_argument("--keep", action="store_true", help="Keep temporary directory")
    args = parser.parse_args()

    exe = str(Path(args.exe).resolve())
    levels = [int(x.strip()) for x in args.levels.split(",") if x.strip()]
    threads_list = [int(x.strip()) for x in args.threads.split(",") if x.strip()]

    tmp_dir = Path(tempfile.mkdtemp(prefix="prism_bench_novel_"))
    corpus_dir = tmp_dir / "corpus"
    corpus_dir.mkdir(parents=True, exist_ok=True)

    try:
        total_bytes = build_corpus(corpus_dir)
        expected_hashes = sha256_tree(corpus_dir)
        print(f"Corpus generated at {corpus_dir}: {total_bytes / (1024 * 1024):.2f} MiB ({len(expected_hashes)} files)")
        print()
        print("| Level | Threads | Archive Size (B) | Ratio (%) | Encode (s) | Decode (s) | SHA-256 |")
        print("|------:|--------:|-----------------:|----------:|-----------:|-----------:|:-------:|")

        for threads in threads_list:
            for level in levels:
                arc_path = tmp_dir / f"out_L{level}_T{threads}.prism"
                dec_dir = tmp_dir / f"dec_L{level}_T{threads}"
                if dec_dir.exists():
                    shutil.rmtree(dec_dir)

                enc_s = run_cmd([exe, "c", str(corpus_dir), str(arc_path), "--level", str(level), "--threads", str(threads), "-y"])
                arc_size = arc_path.stat().st_size
                ratio = (arc_size / total_bytes) * 100.0

                dec_s = run_cmd([exe, "d", str(arc_path), str(dec_dir), "--threads", str(threads), "-y"])
                actual_hashes = sha256_tree(dec_dir)
                ok = actual_hashes == expected_hashes
                sha_str = "PASS (100%)" if ok else "FAIL"

                print(f"| {level} | {threads} | {arc_size:,} | {ratio:.2f}% | {enc_s:.3f} | {dec_s:.3f} | {sha_str} |")

                # Clean up per-run artifacts to save disk space
                arc_path.unlink(missing_ok=True)
                shutil.rmtree(dec_dir, ignore_errors=True)
    finally:
        if not args.keep:
            shutil.rmtree(tmp_dir, ignore_errors=True)


if __name__ == "__main__":
    main()
