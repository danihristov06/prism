#!/usr/bin/env python3
"""Real-world PC benchmark suite for PRISM vs Python raw LZMA2 (read-only on user files)."""

import argparse
import hashlib
import json
import lzma
import os
import shutil
import struct
import subprocess
import tempfile
import time

BENCH_DIR = r"C:\Users\dani\.gemini\antigravity-cli\brain\21d263a4-4cde-4911-a07e-237f1e1494ad\scratch\bench"
LZMA2_REF_JSON = os.path.join(BENCH_DIR, "mega_pc_lzma2_ref.json")
MIN_FREE_HEADROOM = int(3.0 * 1024 * 1024 * 1024)  # 3.0 GB


def check_disk_guard(required_bytes: int):
    free = shutil.disk_usage("C:\\").free
    if free - required_bytes < MIN_FREE_HEADROOM:
        raise RuntimeError(
            f"Disk Space Guard triggered: free={free/1e9:.2f}GB, req={required_bytes/1e9:.2f}GB, "
            f"headroom={(free-required_bytes)/1e9:.2f}GB < 3.00GB"
        )


def collect_files(roots, exts, max_total_mb=25, min_kb=4, max_file_mb=20, recursive=True):
    picked = []
    total = 0
    limit_b = int(max_total_mb * 1048576)
    for r in roots:
        if not os.path.exists(r):
            continue
        if not recursive:
            try:
                with os.scandir(r) as it:
                    entries = sorted(it, key=lambda e: e.name)
                    for entry in entries:
                        if not entry.is_file(follow_symlinks=False):
                            continue
                        if os.path.splitext(entry.name)[1].lower() not in exts:
                            continue
                        try:
                            sz = entry.stat(follow_symlinks=False).st_size
                        except OSError:
                            continue
                        if sz < min_kb * 1024 or sz > max_file_mb * 1048576:
                            continue
                        if total + sz > limit_b and picked:
                            continue
                        picked.append((entry.path, sz))
                        total += sz
                        if total >= limit_b:
                            return picked
            except OSError:
                continue
            continue
        for dp, dns, fns in os.walk(r):
            dns[:] = [d for d in dns if d not in (".git", "node_modules", "__pycache__", "venv", ".venv", "dist")]
            fns.sort()
            for fn in fns:
                if os.path.splitext(fn)[1].lower() not in exts:
                    continue
                p = os.path.join(dp, fn)
                try:
                    sz = os.path.getsize(p)
                except OSError:
                    continue
                if sz < min_kb * 1024 or sz > max_file_mb * 1048576:
                    continue
                if total + sz > limit_b and picked:
                    continue
                picked.append((p, sz))
                total += sz
                if total >= limit_b:
                    return picked
    return picked


def stage_files(file_list, dst_dir):
    os.makedirs(dst_dir, exist_ok=True)
    for idx, (src, _) in enumerate(file_list):
        base = os.path.basename(src)
        dst = os.path.join(dst_dir, f"{idx:03d}_{base}")
        shutil.copy2(src, dst)


def make_lossless_bmp_from_png(png_path, dst_bmp):
    # Minimal pure-Python BMP writer from a real PC PNG using PIL if available, else raw BMP header
    try:
        from PIL import Image
        with Image.open(png_path) as im:
            im.convert("RGB").save(dst_bmp, format="BMP")
        return True
    except Exception:
        return False


def build_workload(name, work_dir):
    """Stage a read-only copy of real PC files for workload `name` into `work_dir`."""
    os.makedirs(work_dir, exist_ok=True)
    if name == "pc_codebase":
        for sub in ("src", "gui", "tools"):
            s = os.path.join(r"C:\code\python\test", sub)
            if os.path.exists(s):
                shutil.copytree(s, os.path.join(work_dir, sub), ignore=shutil.ignore_patterns("__pycache__", "*.pyc"))
    elif name == "pc_json_text":
        stage_files(collect_files([r"C:\code"], {".json", ".txt", ".csv", ".md", ".log"}, max_total_mb=22), work_dir)
    elif name == "pc_png_images":
        stage_files(collect_files([r"C:\Users\dani\Pictures", r"C:\code"], {".png"}, max_total_mb=22), work_dir)
    elif name == "pc_jpg_photos":
        stage_files(collect_files([r"C:\Users\dani\Pictures"], {".jpg", ".jpeg"}, max_total_mb=22), work_dir)
    elif name == "pc_mp4_video":
        stage_files(collect_files([r"C:\Users\dani\Videos", r"C:\Users\dani\Pictures"], {".mp4"}, max_total_mb=25, max_file_mb=25), work_dir)
    elif name == "pc_wav_audio":
        hits = collect_files([r"C:\Windows\Media", r"C:\code", r"C:\games"], {".wav"}, max_total_mb=18)
        stage_files(hits, work_dir)
    elif name == "pc_bmp_images":
        hits = collect_files([r"C:\Windows\Web", r"C:\code"], {".bmp"}, max_total_mb=18)
        if hits:
            stage_files(hits, work_dir)
        else:
            pngs = collect_files([r"C:\Users\dani\Pictures", r"C:\code"], {".png"}, max_total_mb=8, min_kb=50)
            for i, (p, _) in enumerate(pngs[:4]):
                make_lossless_bmp_from_png(p, os.path.join(work_dir, f"img_{i:02d}.bmp"))
    elif name == "pc_fonts_ttf":
        stage_files(collect_files([r"C:\Windows\Fonts"], {".ttf", ".ttc", ".otf"}, max_total_mb=22), work_dir)
    elif name == "pc_win_binaries":
        stage_files(collect_files([r"C:\Windows\System32"], {".dll", ".exe"}, max_total_mb=22, min_kb=64, max_file_mb=10, recursive=False), work_dir)
    elif name == "pc_zip_packages":
        stage_files(collect_files([r"C:\Users\dani\Videos", r"C:\code"], {".zip", ".aab", ".jar", ".docx"}, max_total_mb=22, max_file_mb=22), work_dir)
    elif name == "pc_db_structured":
        hits = collect_files([r"C:\Windows\System32"], {".sdf", ".dat"}, max_total_mb=15, min_kb=64, max_file_mb=15, recursive=False)
        hits.extend(collect_files([r"C:\code"], {".bin", ".dat", ".db", ".sqlite"}, max_total_mb=10, min_kb=64, max_file_mb=10))
        stage_files(hits, work_dir)
    elif name == "pc_mixed_everyday":
        mix = []
        mix.extend(collect_files([r"C:\code\python\test\src"], {".cpp", ".hpp"}, max_total_mb=3))
        mix.extend(collect_files([r"C:\code"], {".json", ".txt"}, max_total_mb=4))
        mix.extend(collect_files([r"C:\Users\dani\Pictures"], {".png"}, max_total_mb=4))
        mix.extend(collect_files([r"C:\Users\dani\Pictures"], {".jpg"}, max_total_mb=4))
        mix.extend(collect_files([r"C:\Windows\Fonts"], {".ttf"}, max_total_mb=3))
        mix.extend(collect_files([r"C:\Windows\System32"], {".dll"}, max_total_mb=4, min_kb=64, max_file_mb=4, recursive=False))
        mix.extend(collect_files([r"C:\Windows\Media"], {".wav"}, max_total_mb=3))
        stage_files(mix, work_dir)
    return work_dir


WORKLOADS = [
    "pc_codebase",
    "pc_json_text",
    "pc_png_images",
    "pc_jpg_photos",
    "pc_mp4_video",
    "pc_wav_audio",
    "pc_bmp_images",
    "pc_fonts_ttf",
    "pc_win_binaries",
    "pc_zip_packages",
    "pc_db_structured",
    "pc_mixed_everyday",
]


def pack_dir_bytes(path: str) -> bytes:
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


def tree_hashes(path: str) -> dict:
    hashes = {}
    for root, dirs, files in os.walk(path):
        dirs.sort()
        files.sort()
        for fn in files:
            full = os.path.join(root, fn)
            rel = os.path.relpath(full, path).replace("\\", "/")
            h = hashlib.sha256()
            with open(full, "rb") as f:
                while True:
                    c = f.read(1048576)
                    if not c:
                        break
                    h.update(c)
            hashes[rel] = h.hexdigest()
    return hashes


def main():
    ap = argparse.ArgumentParser(description="Real-world PC benchmark suite for PRISM vs raw LZMA2")
    ap.add_argument("--exe", required=True, help="Path to prism.exe")
    ap.add_argument("--label", required=True, help="Run label")
    ap.add_argument("--only", default="", help="Comma-separated workload names to run")
    args = ap.parse_args()
    selected = [x.strip() for x in args.only.split(",") if x.strip()] if args.only else WORKLOADS

    os.makedirs(BENCH_DIR, exist_ok=True)
    ref = {}
    if os.path.exists(LZMA2_REF_JSON):
        with open(LZMA2_REF_JSON, "r", encoding="utf-8") as f:
            ref = json.load(f)

    results = {"label": args.label, "normal": {}, "ultra": {}}

    print(f"\n=== Real-World PC Benchmark: {args.label} ({args.exe}) ===", flush=True)
    for mode, lvl in [("normal", 5), ("ultra", 9)]:
        print(f"\n### {mode.upper()} (--level {lvl}) vs Raw LZMA2 (preset={lvl}) ###", flush=True)
        print("| Workload | Orig (MB) | PRISM (MB) | LZMA2 (MB) | Size vs LZMA2 | PRISM Enc | LZMA2 Enc | Speedup | `t` (s) | `t --sha256` (s) |", flush=True)
        print("| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |", flush=True)

        tot_orig = tot_p = tot_l = 0
        tot_p_enc = tot_l_enc = 0.0

        for name in selected:
            with tempfile.TemporaryDirectory(prefix=f"prism_pc_{name}_") as tmp:
                src_dir = os.path.join(tmp, "src")
                build_workload(name, src_dir)
                orig_bytes = sum(
                    os.path.getsize(os.path.join(dp, fn))
                    for dp, _, fns in os.walk(src_dir)
                    for fn in fns
                )
                if orig_bytes == 0:
                    print(f"| `{name}` | 0.00 | SKIP | SKIP | — | — | — | — | — | — |", flush=True)
                    continue

                check_disk_guard(int(orig_bytes * 2.2))

                if name not in ref or mode not in ref[name]:
                    raw = pack_dir_bytes(src_dir)
                    t0 = time.perf_counter()
                    comp = lzma.compress(raw, format=lzma.FORMAT_RAW, filters=[{"id": lzma.FILTER_LZMA2, "preset": lvl}])
                    l_enc = time.perf_counter() - t0
                    t0 = time.perf_counter()
                    dec = lzma.decompress(comp, format=lzma.FORMAT_RAW, filters=[{"id": lzma.FILTER_LZMA2, "preset": lvl}])
                    l_dec = time.perf_counter() - t0
                    assert len(dec) == len(raw)
                    ref.setdefault(name, {"orig_bytes": len(raw)})[mode] = {
                        "bytes": len(comp), "enc_s": round(l_enc, 3), "dec_s": round(l_dec, 3)
                    }
                    with open(LZMA2_REF_JSON, "w", encoding="utf-8") as f:
                        json.dump(ref, f, indent=2)

                l_entry = ref[name][mode]
                l_bytes = l_entry["bytes"]
                l_enc = l_entry["enc_s"]

                arc = os.path.join(tmp, f"{name}.prism")
                t0 = time.perf_counter()
                subprocess.run([args.exe, "c", src_dir, arc, "--level", str(lvl), "-y"], check=True, capture_output=True)
                p_enc = time.perf_counter() - t0
                p_bytes = os.path.getsize(arc)

                t0 = time.perf_counter()
                subprocess.run([args.exe, "t", arc], check=True, capture_output=True)
                t_s = time.perf_counter() - t0

                t0 = time.perf_counter()
                subprocess.run([args.exe, "t", "--sha256", arc], check=True, capture_output=True)
                t_sha_s = time.perf_counter() - t0

                if mode == "normal":
                    ext_dir = os.path.join(tmp, "ext")
                    subprocess.run([args.exe, "d", arc, ext_dir, "-y"], check=True, capture_output=True)
                    assert tree_hashes(src_dir) == tree_hashes(ext_dir), f"Round-trip SHA-256 mismatch on {name}!"

                delta_pct = (p_bytes - l_bytes) / l_bytes * 100.0
                speedup = l_enc / max(0.001, p_enc)
                tot_orig += orig_bytes
                tot_p += p_bytes
                tot_l += l_bytes
                tot_p_enc += p_enc
                tot_l_enc += l_enc

                print(
                    f"| `{name}` | `{orig_bytes/1048576:.2f}` | `{p_bytes/1048576:.2f}` | `{l_bytes/1048576:.2f}` | "
                    f"`{delta_pct:+.2f}%` | `{p_enc:.2f}s` | `{l_enc:.2f}s` | `{speedup:.2f}x` | `{t_s:.2f}s` | `{t_sha_s:.2f}s` |",
                    flush=True,
                )
                results[mode][name] = {
                    "orig_bytes": orig_bytes, "bytes": p_bytes, "lzma2_bytes": l_bytes,
                    "vs_lzma2_pct": round(delta_pct, 2), "enc_s": round(p_enc, 3),
                    "lzma2_enc_s": round(l_enc, 3), "speedup": round(speedup, 2),
                    "t_s": round(t_s, 3), "t_sha_s": round(t_sha_s, 3),
                }

        tot_delta = (tot_p - tot_l) / max(1, tot_l) * 100.0
        tot_speedup = tot_l_enc / max(0.001, tot_p_enc)
        print(
            f"| **TOTAL** | **`{tot_orig/1048576:.2f}`** | **`{tot_p/1048576:.2f}`** | **`{tot_l/1048576:.2f}`** | "
            f"**`{tot_delta:+.2f}%`** | **`{tot_p_enc:.2f}s`** | **`{tot_l_enc:.2f}s`** | **`{tot_speedup:.2f}x`** | — | — |",
            flush=True,
        )

    out_json = os.path.join(BENCH_DIR, f"pc_{args.label}.json")
    with open(out_json, "w", encoding="utf-8") as f:
        json.dump(results, f, indent=2)
    free_gb = shutil.disk_usage("C:\\").free / 1073741824
    print(f"\nSaved {out_json} | C: free = {free_gb:.2f} GiB", flush=True)


if __name__ == "__main__":
    main()
