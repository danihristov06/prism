#!/usr/bin/env python3
"""Autonomous PRISM build, CLI functional test, and 14-workload mega_corpus benchmark pipeline."""

import argparse
import hashlib
import json
import lzma
import math
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import time

BENCH_DIR = r"C:\Users\dani\.gemini\antigravity-cli\brain\21d263a4-4cde-4911-a07e-237f1e1494ad\scratch\bench"
MEGA_CORPUS_DIR = os.path.join(BENCH_DIR, "mega_corpus")
AB_CORPUS_DIR = os.path.join(BENCH_DIR, "ab_corpus")
OUT_DIR = os.path.join(BENCH_DIR, "ab_out")
BUILD_FAST_PY = os.path.join(BENCH_DIR, "build_fast.py")
BUILD_PGO_PY = os.path.join(BENCH_DIR, "build_pgo.py")
DEFAULT_EXE = os.path.join(BENCH_DIR, "build", "prism.exe")
LZMA2_REF_JSON = os.path.join(BENCH_DIR, "mega_lzma2_ref.json")

GAME_TARGETS = [
    ("Asbury Pines", r"C:\games\Asbury.Pines.Build.21450197"),
    ("Grunn", r"C:\games\Grunn.Build.16049048"),
]


def ensure_ab_corpus():
    sys.path.insert(0, BENCH_DIR)
    import ab_bench
    return ab_bench.ensure_corpus()


def gen_source_tree(dst_dir: str):
    if os.path.exists(dst_dir):
        return
    os.makedirs(dst_dir, exist_ok=True)
    rng = random.Random(9001)
    for sub in ("src", "include", "web", "docs"):
        os.makedirs(os.path.join(dst_dir, sub), exist_ok=True)
    for i in range(40):
        cpp = []
        for fn_i in range(80):
            cpp.append(
                f"int compute_node_{i}_{fn_i}(int x, int y) {{\n"
                f"    int acc = (x * {rng.randint(3, 97)}) ^ (y + {fn_i});\n"
                f"    for (int k = 0; k < 16; ++k) acc = (acc << 1) + (k ^ {i});\n"
                f"    return acc & 0x7FFFFFFF;\n"
                f"}}\n"
            )
        with open(os.path.join(dst_dir, "src", f"mod_{i:02d}.cpp"), "w", encoding="utf-8") as f:
            f.write("#include <cstdint>\n" + "\n".join(cpp))
    for i in range(40):
        py = [f"def task_{i}_{k}(val: int) -> int:\n    return (val * {k + 7} + {i}) & 0xFFFF\n" for k in range(60)]
        with open(os.path.join(dst_dir, "web", f"app_{i:02d}.py"), "w", encoding="utf-8") as f:
            f.write("import json\n" + "\n".join(py))
    for i in range(20):
        doc = f"# Module {i}\n\n" + ("Automated benchmark documentation line for PRISM.\n" * 400)
        with open(os.path.join(dst_dir, "docs", f"guide_{i:02d}.md"), "w", encoding="utf-8") as f:
            f.write(doc)


def gen_csv_tabular(path: str, size_bytes: int = 16 * 1024 * 1024):
    if os.path.exists(path):
        return
    rng = random.Random(9002)
    cats = ["compute", "storage", "network", "cache", "auth"]
    regions = ["us-east", "eu-west", "ap-south", "us-west"]
    with open(path, "wb") as f:
        f.write(b"ts,region,category,node_id,cpu_pct,mem_mb,latency_ms,ok\n")
        written = 0
        i = 0
        while written < size_bytes:
            line = (
                f"2026-11-24T{(i // 3600) % 24:02d}:{(i // 60) % 60:02d}:{i % 60:02d}Z,"
                f"{regions[i % 4]},{cats[i % 5]},node-{i % 128:03d},"
                f"{rng.uniform(5.0, 95.0):.2f},{rng.randint(512, 32768)},{rng.uniform(0.5, 120.0):.2f},1\n"
            ).encode("ascii")
            f.write(line)
            written += len(line)
            i += 1


def gen_rgba_textures(path: str, size_bytes: int = 24 * 1024 * 1024):
    if os.path.exists(path):
        return
    # 2048x3072 RGBA32 smooth gradient + noise texture
    w = 2048
    h = size_bytes // (w * 4)
    buf = bytearray(w * h * 4)
    rng = random.Random(9003)
    for y in range(h):
        base_r = (y * 255) // max(1, h - 1)
        base_g = ((y * 3) % 256)
        row_off = y * w * 4
        for x in range(w):
            off = row_off + x * 4
            buf[off] = (base_r + (x >> 3)) & 0xFF
            buf[off + 1] = (base_g + (x >> 2)) & 0xFF
            buf[off + 2] = ((x ^ y) >> 1) & 0xFF
            buf[off + 3] = 255 if (x & 15) else (240 + rng.randint(0, 15))
    with open(path, "wb") as f:
        f.write(buf)


def gen_wav_pcm16(path: str, size_bytes: int = 16 * 1024 * 1024):
    if os.path.exists(path):
        return
    num_samples = size_bytes // 4  # stereo 16-bit
    data_sz = num_samples * 4
    hdr = struct.pack(
        "<4sI4s4sIHHIIHH4sI",
        b"RIFF", 36 + data_sz, b"WAVE",
        b"fmt ", 16, 1, 2, 44100, 44100 * 4, 4, 16,
        b"data", data_sz,
    )
    buf = bytearray(data_sz)
    for i in range(num_samples):
        l_val = int(14000 * math.sin(2.0 * math.pi * 440.0 * i / 44100.0) + 4000 * math.sin(2.0 * math.pi * 880.0 * i / 44100.0))
        r_val = int(14000 * math.sin(2.0 * math.pi * 554.37 * i / 44100.0) + 4000 * math.cos(2.0 * math.pi * 220.0 * i / 44100.0))
        struct.pack_into("<hh", buf, i * 4, l_val, r_val)
    with open(path, "wb") as f:
        f.write(hdr)
        f.write(buf)


def gen_incomp_media(dst_dir: str):
    if os.path.exists(dst_dir):
        return
    os.makedirs(dst_dir, exist_ok=True)
    rng = random.Random(9005)
    specs = [
        ("clip_01.mp4", b"\x00\x00\x00\x18ftypmp42", 8 * 1024 * 1024),
        ("audio_01.ogg", b"OggS\x00\x02", 6 * 1024 * 1024),
        ("photo_01.jpg", b"\xFF\xD8\xFF\xE0\x00\x10JFIF", 5 * 1024 * 1024),
        ("bank_01.resource", b"FSB5\x01\x00\x00\x00", 5 * 1024 * 1024),
    ]
    for name, magic, sz in specs:
        with open(os.path.join(dst_dir, name), "wb") as f:
            f.write(magic)
            f.write(rng.randbytes(sz - len(magic)))


def ensure_mega_corpus() -> dict:
    targets = ensure_ab_corpus()
    os.makedirs(MEGA_CORPUS_DIR, exist_ok=True)

    p_src = os.path.join(MEGA_CORPUS_DIR, "source_tree")
    gen_source_tree(p_src)
    targets["source_tree"] = p_src

    p_csv = os.path.join(MEGA_CORPUS_DIR, "csv_tabular.csv")
    gen_csv_tabular(p_csv)
    targets["csv_tabular"] = p_csv

    p_rgba = os.path.join(MEGA_CORPUS_DIR, "rgba_textures.raw")
    gen_rgba_textures(p_rgba)
    targets["rgba_textures"] = p_rgba

    p_wav = os.path.join(MEGA_CORPUS_DIR, "wav_pcm16.wav")
    gen_wav_pcm16(p_wav)
    targets["wav_pcm16"] = p_wav

    p_inc = os.path.join(MEGA_CORPUS_DIR, "incomp_media")
    gen_incomp_media(p_inc)
    targets["incomp_media"] = p_inc

    return targets


def pack_path_bytes(path: str) -> bytes:
    if os.path.isfile(path):
        with open(path, "rb") as f:
            return f.read()
    buf = bytearray()
    for root, dirs, files in os.walk(path):
        dirs.sort()
        files.sort()
        for fn in files:
            full = os.path.join(root, fn)
            rel = os.path.relpath(full, path).replace("\\", "/").encode("utf-8")
            with open(full, "rb") as f:
                data = f.read()
            buf.extend(struct.pack("<H", len(rel)))
            buf.extend(rel)
            buf.extend(struct.pack("<Q", len(data)))
            buf.extend(data)
    return bytes(buf)


def ensure_lzma2_ref(targets: dict) -> dict:
    if os.path.exists(LZMA2_REF_JSON):
        with open(LZMA2_REF_JSON, "r", encoding="utf-8") as f:
            ref = json.load(f)
        if all(k in ref for k in targets):
            return ref
    else:
        ref = {}

    print("Computing cached raw LZMA2 reference (Python lzma, preset=5 & 9)...", flush=True)
    for name, path in targets.items():
        if name in ref:
            continue
        raw = pack_path_bytes(path)
        entry = {"orig_bytes": len(raw)}
        for mode, preset in [("normal", 5), ("ultra", 9)]:
            t0 = time.perf_counter()
            comp = lzma.compress(raw, format=lzma.FORMAT_RAW, filters=[{"id": lzma.FILTER_LZMA2, "preset": preset}])
            t_enc = time.perf_counter() - t0
            t0 = time.perf_counter()
            dec = lzma.decompress(comp, format=lzma.FORMAT_RAW, filters=[{"id": lzma.FILTER_LZMA2, "preset": preset}])
            t_dec = time.perf_counter() - t0
            assert len(dec) == len(raw)
            entry[mode] = {"bytes": len(comp), "enc_s": round(t_enc, 3), "dec_s": round(t_dec, 3)}
        ref[name] = entry
        print(f"  LZMA2 ref {name:15s}: N={entry['normal']['bytes']:,} B, U={entry['ultra']['bytes']:,} B", flush=True)

    with open(LZMA2_REF_JSON, "w", encoding="utf-8") as f:
        json.dump(ref, f, indent=2)
    return ref


def run_cli_tests(exe: str):
    print("\n=== Running CLI Functional & Overwrite Tests ===", flush=True)
    with tempfile.TemporaryDirectory() as tmp:
        # 1. Single file round-trip + overwrite (-y / -n)
        f1 = os.path.join(tmp, "sample.txt")
        with open(f1, "wb") as f:
            f.write(b"PRISM CLI functional test payload!\n" * 500)
        arc = os.path.join(tmp, "sample.prism")
        subprocess.run([exe, "c", f1, arc, "-y"], check=True, capture_output=True)
        # -n should refuse to overwrite existing archive
        r_no = subprocess.run([exe, "c", f1, arc, "-n"], capture_output=True, text=True)
        assert r_no.returncode != 0, "Expected -n to refuse overwriting existing archive"
        # -y should succeed
        subprocess.run([exe, "c", f1, arc, "-y"], check=True, capture_output=True)
        # Verify & info & meta
        subprocess.run([exe, "t", arc, "--sha256"], check=True, capture_output=True)
        subprocess.run([exe, "i", arc], check=True, capture_output=True)
        r_meta = subprocess.run([exe, "meta", arc], check=True, capture_output=True, text=True)
        assert json.loads(r_meta.stdout)["orig_bytes"] > 0

        # Decompress -n should refuse existing file
        out_f = os.path.join(tmp, "restored.txt")
        subprocess.run([exe, "d", arc, out_f, "-y"], check=True, capture_output=True)
        r_dno = subprocess.run([exe, "d", arc, out_f, "-n"], capture_output=True, text=True)
        assert r_dno.returncode != 0, "Expected d -n to refuse overwriting existing file"

        # 2. Directory + l + x1 + xm
        d_src = os.path.join(tmp, "dir_src")
        os.makedirs(os.path.join(d_src, "sub"), exist_ok=True)
        with open(os.path.join(d_src, "a.txt"), "wb") as f:
            f.write(b"alpha\n" * 100)
        with open(os.path.join(d_src, "sub", "b.bin"), "wb") as f:
            f.write(bytes(range(256)) * 20)
        d_arc = os.path.join(tmp, "dir.prism")
        subprocess.run([exe, "c", d_src, d_arc, "-y"], check=True, capture_output=True)
        r_l = subprocess.run([exe, "l", d_arc], check=True, capture_output=True, text=True)
        assert "a.txt" in r_l.stdout and "sub/b.bin" in r_l.stdout
        x1_out = os.path.join(tmp, "x1_a.txt")
        subprocess.run([exe, "x1", d_arc, "a.txt", x1_out, "-y"], check=True, capture_output=True)
        assert open(x1_out, "rb").read() == b"alpha\n" * 100
        xm_dir = os.path.join(tmp, "xm_out")
        subprocess.run([exe, "xm", d_arc, xm_dir, "a.txt", "sub/b.bin", "-y"], check=True, capture_output=True)
        assert os.path.exists(os.path.join(xm_dir, "sub", "b.bin"))
    print("  All CLI functional & overwrite tests PASSED!", flush=True)


def bench_mega_corpus(exe: str, targets: dict, lzma2_ref: dict, label: str):
    os.makedirs(OUT_DIR, exist_ok=True)
    results = {}
    for mode, lvl in [("normal", 5), ("ultra", 9)]:
        print(f"\n=== Mega Corpus ({mode.upper()}, --level {lvl}) vs Raw LZMA2 ===", flush=True)
        print(f"| Workload | Orig (MB) | PRISM (MB) | LZMA2 (MB) | Size vs LZMA2 | Enc (s) | Dec `t` (s) |", flush=True)
        print(f"| :--- | ---: | ---: | ---: | ---: | ---: | ---: |", flush=True)
        tot_p = tot_l = 0
        mode_res = {}
        for name, path in targets.items():
            arc = os.path.join(OUT_DIR, f"mega_{label}_{name}_{mode}.prism")
            t0 = time.perf_counter()
            r_c = subprocess.run([exe, "c", path, arc, "--level", str(lvl), "-y"], capture_output=True, text=True)
            t_enc = time.perf_counter() - t0
            if r_c.returncode != 0:
                raise RuntimeError(f"Compress failed on {name}: {r_c.stderr}")
            sz = os.path.getsize(arc)

            t0 = time.perf_counter()
            r_t = subprocess.run([exe, "t", arc, "--sha256"], capture_output=True, text=True)
            t_dec = time.perf_counter() - t0
            if r_t.returncode != 0:
                raise RuntimeError(f"Verify failed on {name}: {r_t.stderr}")
            os.remove(arc)

            orig_b = lzma2_ref[name]["orig_bytes"]
            lz_b = lzma2_ref[name][mode]["bytes"]
            tot_p += sz
            tot_l += lz_b
            delta_pct = (sz - lz_b) / lz_b * 100.0
            print(
                f"| `{name}` | `{orig_b/1048576:.2f}` | `{sz/1048576:.2f}` | `{lz_b/1048576:.2f}` | "
                f"`{delta_pct:+.2f}%` | `{t_enc:.2f}` | `{t_dec:.2f}` |",
                flush=True,
            )
            mode_res[name] = {"bytes": sz, "enc_s": round(t_enc, 3), "dec_s": round(t_dec, 3), "vs_lzma2_pct": round(delta_pct, 2)}
        tot_delta = (tot_p - tot_l) / tot_l * 100.0
        print(f"| **TOTAL** | — | **`{tot_p/1048576:.2f}`** | **`{tot_l/1048576:.2f}`** | **`{tot_delta:+.2f}%`** | — | — |", flush=True)
        results[mode] = mode_res
    return results


def bench_games(exe: str, label: str):
    os.makedirs(OUT_DIR, exist_ok=True)
    results = {}
    for gname, gpath in GAME_TARGETS:
        if not os.path.exists(gpath):
            print(f"\n[SKIP] {gname}: not found ({gpath})", flush=True)
            continue
        print(f"\n=== Real Game: {gname} ({gpath}) ===", flush=True)
        print(f"| Mode | Size (Bytes) | Size (MB) | Enc (s) | Dec `t` (s) | Dec `t --sha256` (s) |", flush=True)
        print(f"| :--- | ---: | ---: | ---: | ---: | ---: |", flush=True)
        gres = {}
        for mode, lvl in [("normal", 5), ("ultra", 9)]:
            arc = os.path.join(OUT_DIR, f"game_{label}_{gname.replace(' ', '_')}_{mode}.prism")
            t0 = time.perf_counter()
            subprocess.run([exe, "a", gpath, arc, "--level", str(lvl), "-y"], check=True, capture_output=True)
            t_enc = time.perf_counter() - t0
            sz = os.path.getsize(arc)
            t0 = time.perf_counter()
            subprocess.run([exe, "t", arc], check=True, capture_output=True)
            t_t = time.perf_counter() - t0
            t0 = time.perf_counter()
            subprocess.run([exe, "t", "--sha256", arc], check=True, capture_output=True)
            t_sha = time.perf_counter() - t0
            os.remove(arc)
            print(f"| {mode.capitalize()} (`--level {lvl}`) | `{sz:,}` | `{sz/1048576:.2f} MB` | `{t_enc:.2f}s` | `{t_t:.2f}s` | `{t_sha:.2f}s` |", flush=True)
            gres[mode] = {"bytes": sz, "mb": round(sz / 1048576, 4), "enc_s": round(t_enc, 3), "t_s": round(t_t, 3), "t_sha_s": round(t_sha, 3)}
        results[gname] = gres
    return results


def main():
    ap = argparse.ArgumentParser(description="Autonomous PRISM build, test, and mega-corpus benchmark pipeline")
    ap.add_argument("--label", required=True, help="Run label")
    ap.add_argument("--fast", action="store_true", help="Run fast non-PGO build")
    ap.add_argument("--pgo", action="store_true", help="Run 3-stage PGO build")
    ap.add_argument("--games", action="store_true", help="Also benchmark real game directories")
    ap.add_argument("--exe", default=DEFAULT_EXE, help="Path to prism.exe")
    args = ap.parse_args()

    if args.fast:
        subprocess.run([sys.executable, "-B", BUILD_FAST_PY], check=True)
    elif args.pgo:
        subprocess.run([sys.executable, "-B", BUILD_PGO_PY], check=True)

    run_cli_tests(args.exe)
    targets = ensure_mega_corpus()
    lzma2_ref = ensure_lzma2_ref(targets)
    mega_res = bench_mega_corpus(args.exe, targets, lzma2_ref, args.label)
    game_res = bench_games(args.exe, args.label) if args.games else {}

    out_json = os.path.join(BENCH_DIR, f"mega_{args.label}.json")
    with open(out_json, "w", encoding="utf-8") as f:
        json.dump({"label": args.label, "mega": mega_res, "games": game_res}, f, indent=2)
    print(f"\nSaved -> {out_json}", flush=True)


if __name__ == "__main__":
    main()
