"""Comprehensive PRISM + PRISM Studio full test & single-core parallel baseline suite."""

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import ctypes
import hashlib
import json
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import wave
import zipfile

ROOT_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
if ROOT_DIR not in sys.path:
    sys.path.insert(0, ROOT_DIR)

from PIL import Image
from gui import media_opt, repacker, win_integration
from gui.backend import detect_cpu_info

PRISM_EXE = os.path.join(ROOT_DIR, "prism.exe")
DEFAULT_BASELINE = os.path.join(ROOT_DIR, "tools", "full_tests_baseline.json")


def _sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1048576)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def _get_peak_ram_mb(handle: int) -> float:
    if sys.platform != "win32":
        return 0.0
    try:
        from ctypes import wintypes
        class _PMC(ctypes.Structure):
            _fields_ = [
                ("cb", wintypes.DWORD),
                ("PageFaultCount", wintypes.DWORD),
                ("PeakWorkingSetSize", ctypes.c_size_t),
                ("WorkingSetSize", ctypes.c_size_t),
                ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPagedPoolUsage", ctypes.c_size_t),
                ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
                ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
                ("PagefileUsage", ctypes.c_size_t),
                ("PeakPagefileUsage", ctypes.c_size_t),
                ("PrivateUsage", ctypes.c_size_t),
            ]
        pmc = _PMC()
        pmc.cb = ctypes.sizeof(_PMC)
        if ctypes.windll.psapi.GetProcessMemoryInfo(int(handle), ctypes.byref(pmc), pmc.cb):
            return round(pmc.PeakWorkingSetSize / 1048576.0, 1)
    except Exception:
        pass
    return 0.0


def _run_prism_affined(args: list[str], core_id: int | None = None) -> tuple[int, str, float]:
    t0 = time.perf_counter()
    proc = subprocess.Popen(
        [PRISM_EXE, *args],
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
    )
    if core_id is not None and sys.platform == "win32":
        try:
            ctypes.windll.kernel32.SetProcessAffinityMask(int(proc._handle), 1 << int(core_id))
        except Exception:
            pass
    out, _ = proc.communicate()
    _run_prism_affined.last_ram_mb = _get_peak_ram_mb(int(proc._handle))
    return proc.returncode, out or "", (time.perf_counter() - t0) * 1000.0


def _suite_a_cli_edge_cases(td: str) -> dict:
    results = {}
    sa = os.path.join(td, "suite_a")
    os.makedirs(sa, exist_ok=True)

    # 1. Empty file, 1-byte file, nested unicode dir
    cases = {
        "empty_file": b"",
        "one_byte": b"Z",
    }
    for name, data in cases.items():
        src = os.path.join(sa, f"{name}.bin")
        arc = os.path.join(sa, f"{name}.prism")
        ext = os.path.join(sa, f"{name}_out.bin")
        with open(src, "wb") as f:
            f.write(data)
        rc, out, enc_ms = _run_prism_affined(["c", "-5", "--threads", "1", "-y", src, arc])
        assert rc == 0, f"{name} compress failed: {out}"
        rc, out, dec_ms = _run_prism_affined(["t", "--sha256", arc])
        assert rc == 0, f"{name} verify failed: {out}"
        rc, out, _ = _run_prism_affined(["x", "-y", arc, ext])
        assert rc == 0, f"{name} extract failed: {out}"
        assert _sha256_file(ext) == _sha256_file(src)
        results[f"edge_{name}"] = {"ok": True, "orig_bytes": len(data), "comp_bytes": os.path.getsize(arc), "enc_ms": round(enc_ms, 1), "dec_ms": round(dec_ms, 1)}

    # 2. Empty dir & unicode nested dir + -1/-5/-9 + --meta + -n no-clobber
    udir = os.path.join(sa, "unicode_dir")
    os.makedirs(os.path.join(udir, "empty_sub"), exist_ok=True)
    os.makedirs(os.path.join(udir, "nested_\u00e9\u00e8"), exist_ok=True)
    ufile = os.path.join(udir, "nested_\u00e9\u00e8", "hello.txt")
    with open(ufile, "wb") as f:
        f.write(b"Hello PRISM unicode!\n" * 200)
    uarc = os.path.join(sa, "udir.prism")
    rc, out, enc_ms = _run_prism_affined(["c", "-1", "--meta", "--threads", "1", "-y", udir, uarc])
    assert rc == 0, out
    rc, out, _ = _run_prism_affined(["c", "-1", "-n", udir, uarc])
    assert rc != 0, "Expected -n no-clobber to fail on existing archive"
    rc, out, _ = _run_prism_affined(["l", uarc])
    assert rc == 0 and "hello.txt" in out, out
    uext = os.path.join(sa, "udir_ext")
    rc, out, dec_ms = _run_prism_affined(["x", "-y", uarc, uext])
    assert rc == 0, out
    assert _sha256_file(os.path.join(uext, "nested_\u00e9\u00e8", "hello.txt")) == _sha256_file(ufile)
    results["edge_unicode_dir"] = {"ok": True, "orig_bytes": os.path.getsize(ufile), "comp_bytes": os.path.getsize(uarc), "enc_ms": round(enc_ms, 1), "dec_ms": round(dec_ms, 1)}
    return results


def _suite_e_telemetry_and_corruption(td: str) -> dict:
    """Verify [PROGRESS] stdout contract, corrupted archive rejection, and deep paths."""
    results = {}
    import re

    # 1. [PROGRESS] stdout contract
    t0 = time.perf_counter()
    src = os.path.join(td, "telemetry_src.bin")
    arc = os.path.join(td, "telemetry_src.prism")
    with open(src, "wb") as f:
        f.write((b"PRISM_TELEMETRY_CONTRACT_LINE_0123456789\n") * 8000)
    rc, out, enc_ms = _run_prism_affined(["c", "-5", "--threads", "1", "-y", src, arc])
    assert rc == 0, f"telemetry compress failed: {out}"
    prog_lines = [ln.strip() for ln in out.splitlines() if ln.strip().startswith("[PROGRESS]")]
    assert len(prog_lines) >= 1, f"Expected [PROGRESS] lines in stdout, got:\n{out}"
    last_pct = -1
    for ln in prog_lines:
        m = re.match(r"^\[PROGRESS\]\s+(\d+)\s+(\S+)\s+(\d+)\s+(\d+)\s+(\d+)$", ln)
        assert m is not None, f"Invalid 5-field [PROGRESS] format: {ln!r}"
        pct, _phase, done, total, comp = int(m.group(1)), m.group(2), int(m.group(3)), int(m.group(4)), int(m.group(5))
        assert 0 <= pct <= 100, f"pct out of range: {pct}"
        assert pct >= last_pct, f"Non-monotonic pct: {last_pct} -> {pct}"
        if _phase == "Done":
            assert total > 0 or done >= 0, f"Invalid Done line {ln!r}"
        assert done >= 0 and comp >= 0, f"Negative byte count in {ln!r}"
        last_pct = pct
    results["telemetry_progress_contract"] = {
        "ok": True,
        "orig_bytes": os.path.getsize(src),
        "comp_bytes": os.path.getsize(arc),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 2. Corrupted archive error handling
    t0 = time.perf_counter()
    bad_arc = os.path.join(td, "corrupted.prism")
    with open(arc, "rb") as f:
        raw = bytearray(f.read())
    if len(raw) > 32:
        for i in range(16, min(len(raw), 48)):
            raw[i] ^= 0xFF
    with open(bad_arc, "wb") as f:
        f.write(raw)
    rc_t, out_t, _ = _run_prism_affined(["t", bad_arc])
    assert rc_t != 0, f"Expected non-zero exit code for corrupted archive test, got 0:\n{out_t}"
    bad_out_dir = os.path.join(td, "corrupted_out")
    rc_x, out_x, _ = _run_prism_affined(["x", "-y", bad_arc, bad_out_dir])
    assert rc_x != 0, f"Expected non-zero exit code for corrupted archive extract, got 0:\n{out_x}"
    results["edge_corrupted_archive"] = {
        "ok": True,
        "orig_bytes": len(raw),
        "comp_bytes": len(raw),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 3. Deep-path edge case
    t0 = time.perf_counter()
    deep_root = os.path.join(td, "deep_src")
    nested = os.path.join(deep_root, "a", "b", "c", "d", "e", "f", "g", "h")
    os.makedirs(nested, exist_ok=True)
    deep_file = os.path.join(nested, "deep_payload.txt")
    payload = b"Deep path roundtrip verification payload.\n" * 200
    with open(deep_file, "wb") as f:
        f.write(payload)
    deep_arc = os.path.join(td, "deep.prism")
    deep_out = os.path.join(td, "deep_out")
    rc_c, out_c, _ = _run_prism_affined(["c", "-5", "--threads", "1", "-y", deep_root, deep_arc])
    assert rc_c == 0, f"deep path compress failed: {out_c}"
    rc_x, out_x, _ = _run_prism_affined(["x", "-y", deep_arc, deep_out])
    assert rc_x == 0, f"deep path extract failed: {out_x}"
    extracted = os.path.join(deep_out, "a", "b", "c", "d", "e", "f", "g", "h", "deep_payload.txt")
    assert os.path.isfile(extracted), f"Missing extracted deep file: {extracted}"
    assert _sha256_file(deep_file) == _sha256_file(extracted), "Deep path SHA-256 mismatch"
    results["edge_deep_path"] = {
        "ok": True,
        "orig_bytes": len(payload),
        "comp_bytes": os.path.getsize(deep_arc),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    return results


def _build_codec_corpus(sc: str) -> list[tuple[str, str]]:
    os.makedirs(sc, exist_ok=True)
    rng = random.Random(12345)
    items = []

    # 1. Text source
    p_txt = os.path.join(sc, "text_source.txt")
    with open(p_txt, "wb") as f:
        f.write((b"function test(x) { return x * 2 + 'prism_codec_benchmark'; }\n" * 25000))
    items.append(("codec_text", p_txt))

    # 2. x86 executable (copy of prism.exe)
    items.append(("codec_exec_x86", PRISM_EXE))

    # 3. Record64 stride table
    p_str = os.path.join(sc, "record64.bin")
    with open(p_str, "wb") as f:
        buf = bytearray()
        for i in range(40000):
            buf.extend(struct.pack("<QQQ", 1000000 + i * 16, i ^ 0x55AA, (i * 7) & 0xFFFFFFFF))
        f.write(buf)
    items.append(("codec_stride64", p_str))

    # 4. Repeated pixels (.resS-like, must NOT false-trigger stride)
    p_ress = os.path.join(sc, "fake.resS")
    with open(p_ress, "wb") as f:
        f.write((b"\x00\x00\x00\x00\x10\x20\x30\xff" * 8 + b"\x00" * 64) * 8000)
    items.append(("codec_ress_repeat", p_ress))

    # 5. PCM16 WAV
    p_wav = os.path.join(sc, "audio.wav")
    with wave.open(p_wav, "wb") as wf:
        wf.setnchannels(2); wf.setsampwidth(2); wf.setframerate(44100)
        wf.writeframes(b"".join(struct.pack("<hh", (i * 17) % 30000, (-i * 13) % 30000) for i in range(60000)))
    items.append(("codec_pcm16_wav", p_wav))

    # 6. ZIP deflate (preflate)
    p_zip = os.path.join(sc, "pack.zip")
    with zipfile.ZipFile(p_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        zf.writestr("a.txt", b"AlphaBetaGammaDelta" * 5000)
        zf.writestr("b.bin", bytes((i * 3) & 255 for i in range(60000)))
    items.append(("codec_zip_preflate", p_zip))

    # 7. Incompressible random
    p_rnd = os.path.join(sc, "rand.bin")
    with open(p_rnd, "wb") as f:
        f.write(rng.randbytes(512 * 1024))
    items.append(("codec_incompressible", p_rnd))

    return items


def _suite_b_single_core_parallel(td: str, workers: int) -> dict:
    sc = os.path.join(td, "suite_b")
    items = _build_codec_corpus(sc)
    results = {}

    def _run_one(idx: int, name: str, src: str) -> tuple[str, dict]:
        core_id = idx % max(1, workers)
        arc = os.path.join(sc, f"{name}.prism")
        ext = os.path.join(sc, f"{name}_ext")
        orig_sz = os.path.getsize(src)
        rc, out, enc_ms = _run_prism_affined(["c", "-5", "--threads", "1", "-y", src, arc], core_id=core_id)
        assert rc == 0, f"{name} c failed: {out}"
        rc, out, dec_ms = _run_prism_affined(["t", "--sha256", arc], core_id=core_id)
        assert rc == 0, f"{name} t failed: {out}"
        rc, out, _ = _run_prism_affined(["x", "-y", arc, ext], core_id=core_id)
        assert rc == 0, f"{name} x failed: {out}"
        comp_sz = os.path.getsize(arc)
        return name, {
            "ok": True,
            "orig_bytes": orig_sz,
            "comp_bytes": comp_sz,
            "ratio_pct": round(comp_sz * 100.0 / max(1, orig_sz), 2),
            "enc_ms": round(enc_ms, 1),
            "dec_ms": round(dec_ms, 1),
        }

    with ThreadPoolExecutor(max_workers=workers) as ex:
        futs = [ex.submit(_run_one, idx, name, src) for idx, (name, src) in enumerate(items)]
        for fut in as_completed(futs):
            k, v = fut.result()
            results[k] = v
    return results


def _suite_e_telemetry_and_corruption(td: str) -> dict:
    """Verify [PROGRESS] stdout contract, corrupted archive rejection, and deep paths."""
    results = {}
    import re

    # 1. [PROGRESS] stdout contract
    t0 = time.perf_counter()
    src = os.path.join(td, "telemetry_src.bin")
    arc = os.path.join(td, "telemetry_src.prism")
    with open(src, "wb") as f:
        f.write((b"PRISM_TELEMETRY_CONTRACT_LINE_0123456789\n") * 8000)
    rc, out, enc_ms = _run_prism_affined(["c", "-5", "--threads", "1", "-y", src, arc])
    assert rc == 0, f"telemetry compress failed: {out}"
    prog_lines = [ln.strip() for ln in out.splitlines() if ln.strip().startswith("[PROGRESS]")]
    assert len(prog_lines) >= 1, f"Expected [PROGRESS] lines in stdout, got:\n{out}"
    last_pct = -1
    for ln in prog_lines:
        m = re.match(r"^\[PROGRESS\]\s+(\d+)\s+(\S+)\s+(\d+)\s+(\d+)\s+(\d+)$", ln)
        assert m is not None, f"Invalid 5-field [PROGRESS] format: {ln!r}"
        pct, _phase, done, total, comp = int(m.group(1)), m.group(2), int(m.group(3)), int(m.group(4)), int(m.group(5))
        assert 0 <= pct <= 100, f"pct out of range: {pct}"
        assert pct >= last_pct, f"Non-monotonic pct: {last_pct} -> {pct}"
        if _phase == "Done":
            assert total > 0 or done >= 0, f"Invalid Done line {ln!r}"
        assert done >= 0 and comp >= 0, f"Negative byte count in {ln!r}"
        last_pct = pct
    results["telemetry_progress_contract"] = {
        "ok": True,
        "orig_bytes": os.path.getsize(src),
        "comp_bytes": os.path.getsize(arc),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 2. Corrupted archive error handling
    t0 = time.perf_counter()
    bad_arc = os.path.join(td, "corrupted.prism")
    with open(arc, "rb") as f:
        raw = bytearray(f.read())
    if len(raw) > 32:
        for i in range(16, min(len(raw), 48)):
            raw[i] ^= 0xFF
    with open(bad_arc, "wb") as f:
        f.write(raw)
    rc_t, out_t, _ = _run_prism_affined(["t", bad_arc])
    assert rc_t != 0, f"Expected non-zero exit code for corrupted archive test, got 0:\n{out_t}"
    bad_out_dir = os.path.join(td, "corrupted_out")
    rc_x, out_x, _ = _run_prism_affined(["x", "-y", bad_arc, bad_out_dir])
    assert rc_x != 0, f"Expected non-zero exit code for corrupted archive extract, got 0:\n{out_x}"
    results["edge_corrupted_archive"] = {
        "ok": True,
        "orig_bytes": len(raw),
        "comp_bytes": len(raw),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 3. Deep-path edge case
    t0 = time.perf_counter()
    deep_root = os.path.join(td, "deep_src")
    nested = os.path.join(deep_root, "a", "b", "c", "d", "e", "f", "g", "h")
    os.makedirs(nested, exist_ok=True)
    deep_file = os.path.join(nested, "deep_payload.txt")
    payload = b"Deep path roundtrip verification payload.\n" * 200
    with open(deep_file, "wb") as f:
        f.write(payload)
    deep_arc = os.path.join(td, "deep.prism")
    deep_out = os.path.join(td, "deep_out")
    rc_c, out_c, _ = _run_prism_affined(["c", "-5", "--threads", "1", "-y", deep_root, deep_arc])
    assert rc_c == 0, f"deep path compress failed: {out_c}"
    rc_x, out_x, _ = _run_prism_affined(["x", "-y", deep_arc, deep_out])
    assert rc_x == 0, f"deep path extract failed: {out_x}"
    extracted = os.path.join(deep_out, "a", "b", "c", "d", "e", "f", "g", "h", "deep_payload.txt")
    assert os.path.isfile(extracted), f"Missing extracted deep file: {extracted}"
    assert _sha256_file(deep_file) == _sha256_file(extracted), "Deep path SHA-256 mismatch"
    results["edge_deep_path"] = {
        "ok": True,
        "orig_bytes": len(payload),
        "comp_bytes": os.path.getsize(deep_arc),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    return results


def _suite_c_media_throughput(td: str) -> dict:
    sm = os.path.join(td, "suite_c")
    img_dir = os.path.join(sm, "imgs")
    aud_dir = os.path.join(sm, "auds")
    os.makedirs(img_dir, exist_ok=True)
    os.makedirs(aud_dir, exist_ok=True)
    results = {}
    caps = media_opt.detect_media_capabilities()

    # Multi-image batch (6 PNGs + 4 JPEGs)
    rng = random.Random(99)
    im = Image.new("RGB", (256, 256))
    px = im.load()
    for y in range(256):
        for x in range(256):
            px[x, y] = ((x * 2 + rng.randint(0, 8)) & 255, (y * 3) & 255, (x ^ y) & 255)
    for i in range(6):
        im.save(os.path.join(img_dir, f"img_{i}.png"), format="PNG", compress_level=6)
    for i in range(4):
        im.save(os.path.join(img_dir, f"pic_{i}.jpg"), format="JPEG", quality=90)

    t0 = time.perf_counter()
    out_img = os.path.join(sm, "out_img_native")
    st_img = media_opt.reencode_standalone([img_dir], output_dir=out_img, image_mode="native", video_mode="off", audio_mode="off", output_mode="folder")
    img_ms = (time.perf_counter() - t0) * 1000.0
    results["media_batch_img_native"] = {"ok": True, "orig_bytes": st_img.get("orig_bytes", 0), "comp_bytes": st_img.get("new_bytes", 0), "enc_ms": round(img_ms, 1)}

    # Multi-audio batch (6 WAVs)
    for i in range(6):
        wp = os.path.join(aud_dir, f"t_{i}.wav")
        with wave.open(wp, "wb") as wf:
            wf.setnchannels(2); wf.setsampwidth(2); wf.setframerate(44100)
            wf.writeframes(b"\x00\x00\x01\x00" * 44100)
    t0 = time.perf_counter()
    out_aud = os.path.join(sm, "out_aud_lossless")
    st_aud = media_opt.reencode_standalone([aud_dir], output_dir=out_aud, image_mode="off", video_mode="off", audio_mode="lossless", output_mode="folder")
    aud_ms = (time.perf_counter() - t0) * 1000.0
    assert st_aud["converted_count"] == 6, st_aud
    results["media_batch_aud_lossless"] = {"ok": True, "orig_bytes": st_aud["orig_bytes"], "comp_bytes": st_aud["new_bytes"], "enc_ms": round(aud_ms, 1)}

    # Combined image + audio batch
    mix_dir = os.path.join(sm, "mix")
    os.makedirs(mix_dir, exist_ok=True)
    for f in os.listdir(img_dir):
        shutil.copy2(os.path.join(img_dir, f), os.path.join(mix_dir, f))
    for f in os.listdir(aud_dir):
        shutil.copy2(os.path.join(aud_dir, f), os.path.join(mix_dir, f))
    t0 = time.perf_counter()
    out_mix = os.path.join(sm, "out_mix")
    st_mix = media_opt.reencode_standalone([mix_dir], output_dir=out_mix, image_mode="native", video_mode="off", audio_mode="lossless", output_mode="folder")
    mix_ms = (time.perf_counter() - t0) * 1000.0
    results["media_batch_mixed"] = {"ok": True, "orig_bytes": st_mix.get("orig_bytes", 0), "comp_bytes": st_mix.get("new_bytes", 0), "enc_ms": round(mix_ms, 1)}

    # Video lossless check
    if caps.get("ffmpeg") and caps.get("lossless_video_encoder"):
        v_in = os.path.join(sm, "raw.avi")
        subprocess.run([caps["ffmpeg"], "-y", "-v", "error", "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=24:duration=2", "-c:v", "mjpeg", "-q:v", "2", v_in], check=True)
        out_v = os.path.join(sm, "out_vid")
        t0 = time.perf_counter()
        st_v = media_opt.reencode_standalone([v_in], output_dir=out_v, image_mode="off", video_mode="lossless", audio_mode="off", output_mode="folder")
        v_ms = (time.perf_counter() - t0) * 1000.0
        results["media_vid_lossless"] = {"ok": True, "orig_bytes": st_v.get("orig_bytes", os.path.getsize(v_in)), "comp_bytes": st_v.get("new_bytes", 0), "enc_ms": round(v_ms, 1)}

    return results


def _suite_e_telemetry_and_corruption(td: str) -> dict:
    """Verify [PROGRESS] stdout contract, corrupted archive rejection, and deep paths."""
    results = {}
    import re

    # 1. [PROGRESS] stdout contract
    t0 = time.perf_counter()
    src = os.path.join(td, "telemetry_src.bin")
    arc = os.path.join(td, "telemetry_src.prism")
    with open(src, "wb") as f:
        f.write((b"PRISM_TELEMETRY_CONTRACT_LINE_0123456789\n") * 8000)
    rc, out, enc_ms = _run_prism_affined(["c", "-5", "--threads", "1", "-y", src, arc])
    assert rc == 0, f"telemetry compress failed: {out}"
    prog_lines = [ln.strip() for ln in out.splitlines() if ln.strip().startswith("[PROGRESS]")]
    assert len(prog_lines) >= 1, f"Expected [PROGRESS] lines in stdout, got:\n{out}"
    last_pct = -1
    for ln in prog_lines:
        m = re.match(r"^\[PROGRESS\]\s+(\d+)\s+(\S+)\s+(\d+)\s+(\d+)\s+(\d+)$", ln)
        assert m is not None, f"Invalid 5-field [PROGRESS] format: {ln!r}"
        pct, _phase, done, total, comp = int(m.group(1)), m.group(2), int(m.group(3)), int(m.group(4)), int(m.group(5))
        assert 0 <= pct <= 100, f"pct out of range: {pct}"
        assert pct >= last_pct, f"Non-monotonic pct: {last_pct} -> {pct}"
        if _phase == "Done":
            assert total > 0 or done >= 0, f"Invalid Done line {ln!r}"
        assert done >= 0 and comp >= 0, f"Negative byte count in {ln!r}"
        last_pct = pct
    results["telemetry_progress_contract"] = {
        "ok": True,
        "orig_bytes": os.path.getsize(src),
        "comp_bytes": os.path.getsize(arc),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 2. Corrupted archive error handling
    t0 = time.perf_counter()
    bad_arc = os.path.join(td, "corrupted.prism")
    with open(arc, "rb") as f:
        raw = bytearray(f.read())
    if len(raw) > 32:
        for i in range(16, min(len(raw), 48)):
            raw[i] ^= 0xFF
    with open(bad_arc, "wb") as f:
        f.write(raw)
    rc_t, out_t, _ = _run_prism_affined(["t", bad_arc])
    assert rc_t != 0, f"Expected non-zero exit code for corrupted archive test, got 0:\n{out_t}"
    bad_out_dir = os.path.join(td, "corrupted_out")
    rc_x, out_x, _ = _run_prism_affined(["x", "-y", bad_arc, bad_out_dir])
    assert rc_x != 0, f"Expected non-zero exit code for corrupted archive extract, got 0:\n{out_x}"
    results["edge_corrupted_archive"] = {
        "ok": True,
        "orig_bytes": len(raw),
        "comp_bytes": len(raw),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 3. Deep-path edge case
    t0 = time.perf_counter()
    deep_root = os.path.join(td, "deep_src")
    nested = os.path.join(deep_root, "a", "b", "c", "d", "e", "f", "g", "h")
    os.makedirs(nested, exist_ok=True)
    deep_file = os.path.join(nested, "deep_payload.txt")
    payload = b"Deep path roundtrip verification payload.\n" * 200
    with open(deep_file, "wb") as f:
        f.write(payload)
    deep_arc = os.path.join(td, "deep.prism")
    deep_out = os.path.join(td, "deep_out")
    rc_c, out_c, _ = _run_prism_affined(["c", "-5", "--threads", "1", "-y", deep_root, deep_arc])
    assert rc_c == 0, f"deep path compress failed: {out_c}"
    rc_x, out_x, _ = _run_prism_affined(["x", "-y", deep_arc, deep_out])
    assert rc_x == 0, f"deep path extract failed: {out_x}"
    extracted = os.path.join(deep_out, "a", "b", "c", "d", "e", "f", "g", "h", "deep_payload.txt")
    assert os.path.isfile(extracted), f"Missing extracted deep file: {extracted}"
    assert _sha256_file(deep_file) == _sha256_file(extracted), "Deep path SHA-256 mismatch"
    results["edge_deep_path"] = {
        "ok": True,
        "orig_bytes": len(payload),
        "comp_bytes": os.path.getsize(deep_arc),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    return results


def _suite_d_integration() -> dict:
    results = {}

    # 1. Dual ETA & _OverallRepackProgress edge cases
    evs = []
    p = repacker._OverallRepackProgress(4000, True, time.perf_counter() - 10.0, lambda d: evs.append(d))
    p.begin_batch(1, 4, 1000)
    p.emit("extract", 100, "Extracted")
    p.emit("media", 50, "Media", step_eta=5.0)
    p.emit("pack", 90, "Packing", step_eta=2.0)
    p.finish_batch()
    p.begin_batch(2, 4, 1000)
    p.emit("extract", 50, "Extracting")
    assert evs[0]["total_elapsed"] >= 10.0
    assert evs[2]["total_eta_sec"] > evs[2]["step_eta_sec"], f"Total ETA should exceed step ETA: {evs[2]}"
    assert evs[3]["processed_bytes"] >= 1000
    assert evs[3]["step_elapsed"] < evs[2]["total_elapsed"]
    results["eta_dual_progress"] = {"ok": True, "orig_bytes": 4000, "comp_bytes": 4000, "enc_ms": 1.0}

    # 2. CPU detection & win_integration
    cpu = detect_cpu_info()
    assert 1 <= cpu["physical_cores"] <= cpu["logical_threads"]
    _ = win_integration.is_prism_associated()
    results["cpu_and_win_assoc"] = {"ok": True, "orig_bytes": cpu["logical_threads"], "comp_bytes": cpu["physical_cores"], "enc_ms": 1.0}

    # 3. Existing test suites + node --check
    for name, cmd in [
        ("test_gui_backend", [sys.executable, "-B", os.path.join(ROOT_DIR, "tools", "test_gui_backend.py")]),
        ("test_prism_mcp", [sys.executable, "-B", os.path.join(ROOT_DIR, "tools", "test_prism_mcp.py")]),
        ("node_check_app_js", ["node", "--check", os.path.join(ROOT_DIR, "gui", "ui", "app.js")]),
    ]:
        t0 = time.perf_counter()
        res = subprocess.run(cmd, capture_output=True, text=True)
        ms = (time.perf_counter() - t0) * 1000.0
        assert res.returncode == 0, f"{name} failed:\n{res.stdout}\n{res.stderr}"
        results[name] = {"ok": True, "orig_bytes": 1, "comp_bytes": 1, "enc_ms": round(ms, 1)}

    return results


def _suite_e_telemetry_and_corruption(td: str) -> dict:
    """Verify [PROGRESS] stdout contract, corrupted archive rejection, and deep paths."""
    results = {}
    import re

    # 1. [PROGRESS] stdout contract
    t0 = time.perf_counter()
    src = os.path.join(td, "telemetry_src.bin")
    arc = os.path.join(td, "telemetry_src.prism")
    with open(src, "wb") as f:
        f.write((b"PRISM_TELEMETRY_CONTRACT_LINE_0123456789\n") * 8000)
    rc, out, enc_ms = _run_prism_affined(["c", "-5", "--threads", "1", "-y", src, arc])
    assert rc == 0, f"telemetry compress failed: {out}"
    prog_lines = [ln.strip() for ln in out.splitlines() if ln.strip().startswith("[PROGRESS]")]
    assert len(prog_lines) >= 1, f"Expected [PROGRESS] lines in stdout, got:\n{out}"
    last_pct = -1
    for ln in prog_lines:
        m = re.match(r"^\[PROGRESS\]\s+(\d+)\s+(\S+)\s+(\d+)\s+(\d+)\s+(\d+)$", ln)
        assert m is not None, f"Invalid 5-field [PROGRESS] format: {ln!r}"
        pct, _phase, done, total, comp = int(m.group(1)), m.group(2), int(m.group(3)), int(m.group(4)), int(m.group(5))
        assert 0 <= pct <= 100, f"pct out of range: {pct}"
        assert pct >= last_pct, f"Non-monotonic pct: {last_pct} -> {pct}"
        if _phase == "Done":
            assert total > 0 or done >= 0, f"Invalid Done line {ln!r}"
        assert done >= 0 and comp >= 0, f"Negative byte count in {ln!r}"
        last_pct = pct
    results["telemetry_progress_contract"] = {
        "ok": True,
        "orig_bytes": os.path.getsize(src),
        "comp_bytes": os.path.getsize(arc),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 2. Corrupted archive error handling
    t0 = time.perf_counter()
    bad_arc = os.path.join(td, "corrupted.prism")
    with open(arc, "rb") as f:
        raw = bytearray(f.read())
    if len(raw) > 32:
        for i in range(16, min(len(raw), 48)):
            raw[i] ^= 0xFF
    with open(bad_arc, "wb") as f:
        f.write(raw)
    rc_t, out_t, _ = _run_prism_affined(["t", bad_arc])
    assert rc_t != 0, f"Expected non-zero exit code for corrupted archive test, got 0:\n{out_t}"
    bad_out_dir = os.path.join(td, "corrupted_out")
    rc_x, out_x, _ = _run_prism_affined(["x", "-y", bad_arc, bad_out_dir])
    assert rc_x != 0, f"Expected non-zero exit code for corrupted archive extract, got 0:\n{out_x}"
    results["edge_corrupted_archive"] = {
        "ok": True,
        "orig_bytes": len(raw),
        "comp_bytes": len(raw),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 3. Deep-path edge case
    t0 = time.perf_counter()
    deep_root = os.path.join(td, "deep_src")
    nested = os.path.join(deep_root, "a", "b", "c", "d", "e", "f", "g", "h")
    os.makedirs(nested, exist_ok=True)
    deep_file = os.path.join(nested, "deep_payload.txt")
    payload = b"Deep path roundtrip verification payload.\n" * 200
    with open(deep_file, "wb") as f:
        f.write(payload)
    deep_arc = os.path.join(td, "deep.prism")
    deep_out = os.path.join(td, "deep_out")
    rc_c, out_c, _ = _run_prism_affined(["c", "-5", "--threads", "1", "-y", deep_root, deep_arc])
    assert rc_c == 0, f"deep path compress failed: {out_c}"
    rc_x, out_x, _ = _run_prism_affined(["x", "-y", deep_arc, deep_out])
    assert rc_x == 0, f"deep path extract failed: {out_x}"
    extracted = os.path.join(deep_out, "a", "b", "c", "d", "e", "f", "g", "h", "deep_payload.txt")
    assert os.path.isfile(extracted), f"Missing extracted deep file: {extracted}"
    assert _sha256_file(deep_file) == _sha256_file(extracted), "Deep path SHA-256 mismatch"
    results["edge_deep_path"] = {
        "ok": True,
        "orig_bytes": len(payload),
        "comp_bytes": os.path.getsize(deep_arc),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    return results


def _suite_f_streaming_repack(td):
    """Verify native streaming repack (`prism r`) for ZIP, TAR, TAR.GZ, GZ, CRC reject, and Zip-Slip."""
    import gzip
    import io
    import tarfile
    import zipfile

    results = {}

    # 1. ZIP (Store + Deflate + nested dirs + Zip-Slip entry ignored)
    t0 = time.perf_counter()
    zpath = os.path.join(td, "repack_test.zip")
    zout = os.path.join(td, "repack_test.prism")
    zext = os.path.join(td, "repack_zip_ext")
    p_xml = (b"<sensor name=\"temp\" value=\"42.5\"/>\n") * 2500
    p_txt = (b"PRISM_STREAM_REPACK_TEXT_LINE_ABCDEF0123456789\n") * 2000
    p_sto = (b"STORED_REPEAT_PAYLOAD_9876543210\n") * 1500
    with zipfile.ZipFile(zpath, "w") as zf:
        zf.writestr("sub/a.xml", p_xml, compress_type=zipfile.ZIP_DEFLATED)
        zf.writestr("sub/b.xml", p_xml, compress_type=zipfile.ZIP_DEFLATED)
        zf.writestr("notes.txt", p_txt, compress_type=zipfile.ZIP_DEFLATED)
        zf.writestr("raw/stored.txt", p_sto, compress_type=zipfile.ZIP_STORED)
        zf.writestr("../evil_escape.txt", b"should_be_dropped", compress_type=zipfile.ZIP_DEFLATED)
    rc, out, _ = _run_prism_affined(["r", "--level", "5", "--threads", "2", "-y", zpath, zout])
    assert rc == 0, f"prism r zip failed: {out}"
    rc_t, out_t, _ = _run_prism_affined(["t", zout, "--sha256"])
    assert rc_t == 0, f"prism t repacked zip failed: {out_t}"
    rc_d, out_d, _ = _run_prism_affined(["d", zout, zext, "-y"])
    assert rc_d == 0, f"prism d repacked zip failed: {out_d}"
    assert not os.path.exists(os.path.join(td, "evil_escape.txt")), "Zip-Slip escaped!"
    assert not os.path.exists(os.path.join(zext, "evil_escape.txt")), "Zip-Slip entry should be dropped!"
    assert open(os.path.join(zext, "sub", "a.xml"), "rb").read() == p_xml
    assert open(os.path.join(zext, "sub", "b.xml"), "rb").read() == p_xml
    assert open(os.path.join(zext, "notes.txt"), "rb").read() == p_txt
    assert open(os.path.join(zext, "raw", "stored.txt"), "rb").read() == p_sto
    assert os.path.getsize(zout) < os.path.getsize(zpath), "Repacked ZIP should be smaller"
    results["repack_zip_stream"] = {
        "ok": True,
        "orig_bytes": os.path.getsize(zpath),
        "comp_bytes": os.path.getsize(zout),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 2. Corrupted ZIP CRC-32 must fail
    t0 = time.perf_counter()
    bad_z = os.path.join(td, "bad_crc.zip")
    bad_out = os.path.join(td, "bad_crc.prism")
    with zipfile.ZipFile(bad_z, "w", compression=zipfile.ZIP_STORED) as zf:
        zf.writestr("hello.txt", b"hello crc world")
    raw = bytearray(open(bad_z, "rb").read())
    pos = raw.find(b"hello crc world")
    assert pos >= 0
    raw[pos] ^= 0x55
    open(bad_z, "wb").write(raw)
    rc_bad, _, _ = _run_prism_affined(["r", "--level", "1", "-y", bad_z, bad_out])
    assert rc_bad != 0, "Corrupted ZIP CRC-32 must fail repack"
    assert not os.path.exists(bad_out), "Failed repack must not leave output file"
    results["repack_zip_bad_crc"] = {
        "ok": True,
        "orig_bytes": len(raw),
        "comp_bytes": len(raw),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 3. TAR & TAR.GZ & plain GZ
    t0 = time.perf_counter()
    tpath = os.path.join(td, "repack_test.tar")
    tgzpath = os.path.join(td, "repack_test.tar.gz")
    gzpath = os.path.join(td, "single.log.gz")
    with tarfile.open(tpath, "w") as tf:
        for nm, body in [("dir/a.xml", p_xml), ("dir/b.txt", p_txt)]:
            ti = tarfile.TarInfo(nm)
            ti.size = len(body)
            tf.addfile(ti, io.BytesIO(body))
    with open(tpath, "rb") as fi, gzip.open(tgzpath, "wb") as fo:
        fo.write(fi.read())
    with gzip.open(gzpath, "wb") as fo:
        fo.write(p_txt)

    tout = os.path.join(td, "repack_tar.prism")
    text = os.path.join(td, "repack_tar_ext")
    assert _run_prism_affined(["r", "--level", "5", "-y", tpath, tout])[0] == 0
    assert _run_prism_affined(["d", tout, text, "-y"])[0] == 0
    assert open(os.path.join(text, "dir", "a.xml"), "rb").read() == p_xml
    assert open(os.path.join(text, "dir", "b.txt"), "rb").read() == p_txt

    tgzout = os.path.join(td, "repack_tgz.prism")
    tgzext = os.path.join(td, "repack_tgz_ext")
    assert _run_prism_affined(["r", "--level", "5", "-y", tgzpath, tgzout])[0] == 0
    assert _run_prism_affined(["d", tgzout, tgzext, "-y"])[0] == 0
    assert open(os.path.join(tgzext, "dir", "a.xml"), "rb").read() == p_xml
    assert open(os.path.join(tgzext, "dir", "b.txt"), "rb").read() == p_txt

    gzout = os.path.join(td, "repack_gz.prism")
    gzext = os.path.join(td, "repack_gz_ext")
    assert _run_prism_affined(["r", "--level", "5", "-y", gzpath, gzout])[0] == 0
    assert _run_prism_affined(["d", gzout, gzext, "-y"])[0] == 0
    assert open(os.path.join(gzext, "single.log"), "rb").read() == p_txt

    results["repack_tar_gz_stream"] = {
        "ok": True,
        "orig_bytes": os.path.getsize(tgzpath),
        "comp_bytes": os.path.getsize(tgzout),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    return results


def _suite_g_fast_unified(td):
    """Verify unified PRISM fast-tier (L1 & L2: QLFC_FAST + HC4 LZMA2) across c, r, t --sha256, d, l, x1, xm, i, meta, plus v2.0.8 compat."""
    import random
    import zipfile

    results = {}

    # 1. L1 directory archive (>9 MiB text/binary + incompressible store bucket)
    t0 = time.perf_counter()
    fdir = os.path.join(td, "fast_l1_dir")
    os.makedirs(os.path.join(fdir, "sub"), exist_ok=True)
    big_txt = (b"PRISM_UNIFIED_FAST_L1_TEXT_RECORD_0123456789_ABCDEFGHIJKLMNOPQRSTUVWXYZ\n") * 150_000  # ~10.65 MiB
    small_json = (b'{"id":123,"status":"ok","msg":"fast_unified_payload"}\n') * 2000
    rng = random.Random(20261226)
    incomp = rng.randbytes(512 * 1024)
    p_big = os.path.join(fdir, "big.log")
    p_json = os.path.join(fdir, "sub", "data.json")
    p_rand = os.path.join(fdir, "sub", "rand.bin")
    open(p_big, "wb").write(big_txt)
    open(p_json, "wb").write(small_json)
    open(p_rand, "wb").write(incomp)

    arc1 = os.path.join(td, "fast_l1.prism")
    ext1 = os.path.join(td, "fast_l1_ext")
    x1_out = os.path.join(td, "fast_l1_x1.json")
    xm_dir = os.path.join(td, "fast_l1_xm")

    rc, out, _ = _run_prism_affined(["c", "--level", "1", "--threads", "4", "-y", fdir, arc1])
    assert rc == 0, f"prism c L1 fast dir failed: {out}"
    rc, out, _ = _run_prism_affined(["t", arc1, "--sha256"])
    assert rc == 0, f"prism t L1 fast dir failed: {out}"
    rc, out, _ = _run_prism_affined(["l", arc1])
    assert rc == 0 and "big.log" in out, f"prism l L1 fast dir failed: {out}"
    rc, out, _ = _run_prism_affined(["d", arc1, ext1, "-y"])
    assert rc == 0, f"prism d L1 fast dir failed: {out}"
    assert _sha256_file(os.path.join(ext1, "big.log")) == _sha256_file(p_big)
    assert _sha256_file(os.path.join(ext1, "sub", "data.json")) == _sha256_file(p_json)
    assert _sha256_file(os.path.join(ext1, "sub", "rand.bin")) == _sha256_file(p_rand)
    rc, out, _ = _run_prism_affined(["x1", arc1, "sub/data.json", x1_out, "-y"])
    assert rc == 0 and open(x1_out, "rb").read() == small_json, f"prism x1 L1 fast failed: {out}"
    rc, out, _ = _run_prism_affined(["xm", arc1, xm_dir, "big.log", "sub/rand.bin", "-y"])
    assert rc == 0, f"prism xm L1 fast failed: {out}"
    assert open(os.path.join(xm_dir, "big.log"), "rb").read() == big_txt
    assert open(os.path.join(xm_dir, "sub", "rand.bin"), "rb").read() == incomp

    orig_l1 = len(big_txt) + len(small_json) + len(incomp)
    assert os.path.getsize(arc1) < orig_l1 * 0.25, "L1 fast dir archive should compress well"
    results["fast_unified_l1_dir"] = {
        "ok": True,
        "orig_bytes": orig_l1,
        "comp_bytes": os.path.getsize(arc1),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 2. L2 single-stream (small + >10 MiB text/binary) & L1/L2 repack + PMET + v2.0.8 compat
    t0 = time.perf_counter()
    s_small = os.path.join(td, "fast_l2_small.txt")
    s_big = os.path.join(td, "fast_l2_big.txt")
    open(s_small, "wb").write(small_json)
    open(s_big, "wb").write(big_txt)

    for tag, src_p, lvl in [("sm", s_small, "2"), ("bg", s_big, "2")]:
        a_p = os.path.join(td, f"fast_l2_{tag}.prism")
        d_p = os.path.join(td, f"fast_l2_{tag}.out")
        rc, out, _ = _run_prism_affined(["c", "--level", lvl, "--threads", "4", "-y", src_p, a_p])
        assert rc == 0, f"prism c L2 single {tag} failed: {out}"
        rc, info_out, _ = _run_prism_affined(["i", a_p])
        assert rc == 0 and "ZSTD" not in info_out, f"prism i L2 single {tag} unexpectedly mentions ZSTD: {info_out}"
        rc, out, _ = _run_prism_affined(["t", a_p, "--sha256"])
        assert rc == 0, f"prism t L2 single {tag} failed: {out}"
        rc, out, _ = _run_prism_affined(["d", a_p, d_p, "-y"])
        assert rc == 0, f"prism d L2 single {tag} failed: {out}"
        assert _sha256_file(d_p) == _sha256_file(src_p)

    # Repack at L1 and L2 with --meta (also tests cmd_repack PMET footer)
    rz_path = os.path.join(td, "fast_repack.zip")
    with zipfile.ZipFile(rz_path, "w") as zf:
        zf.writestr("a/doc.json", small_json, compress_type=zipfile.ZIP_DEFLATED)
        zf.writestr("b/doc2.json", small_json, compress_type=zipfile.ZIP_DEFLATED)
        zf.writestr("c/rand.bin", incomp[:65536], compress_type=zipfile.ZIP_STORED)

    for lvl in ("1", "2"):
        r_arc = os.path.join(td, f"fast_repack_l{lvl}.prism")
        r_ext = os.path.join(td, f"fast_repack_l{lvl}_ext")
        r_x1 = os.path.join(td, f"fast_repack_l{lvl}_x1.json")
        rc, out, _ = _run_prism_affined(["r", "--level", lvl, "--threads", "4", "--meta", "-y", rz_path, r_arc])
        assert rc == 0, f"prism r L{lvl} failed: {out}"
        rc, meta_out, _ = _run_prism_affined(["meta", r_arc])
        assert rc == 0 and '"has_pmet":true' in meta_out, f"prism r --meta L{lvl} missing PMET: {meta_out}"
        rc, out, _ = _run_prism_affined(["t", r_arc, "--sha256"])
        assert rc == 0, f"prism t repack L{lvl} failed: {out}"
        rc, out, _ = _run_prism_affined(["d", r_arc, r_ext, "-y"])
        assert rc == 0, f"prism d repack L{lvl} failed: {out}"
        assert open(os.path.join(r_ext, "a", "doc.json"), "rb").read() == small_json
        assert open(os.path.join(r_ext, "b", "doc2.json"), "rb").read() == small_json
        assert open(os.path.join(r_ext, "c", "rand.bin"), "rb").read() == incomp[:65536]
        rc, out, _ = _run_prism_affined(["x1", r_arc, "a/doc.json", r_x1, "-y"])
        assert rc == 0 and open(r_x1, "rb").read() == small_json, f"prism x1 repack L{lvl} failed: {out}"

    # Format v2 checks: (1) reject legacy v1 archives cleanly, (2) FIPS 180-4 SHA-256 parity, (3) BUCKET_STORE raw bit-flip rejection
    import struct as _struct, hashlib as _hashlib, json as _json
    v1_arc = os.path.join(td, "legacy_v1_reject.prism")
    with open(v1_arc, "wb") as vf:
        vf.write(b"PRIS" + _struct.pack("<IIQQ", 1, 0, 10, 10) + (b"\x00" * 10))
    rc_v1, out_v1, _ = _run_prism_affined(["t", v1_arc, "--sha256"])
    assert rc_v1 != 0, "Legacy v1 archive MUST be rejected by Format v2!"
    assert "v1" in out_v1.lower() or "format v2" in out_v1.lower(), f"Expected v1 rejection msg, got: {out_v1}"

    # FIPS 180-4 SHA-256 parity (tests SHA-NI fix!)
    for label, payload in [("abc", b"abc"), ("rand1m", os.urandom(1024 * 1024))]:
        sf = os.path.join(td, f"fips_{label}.bin")
        sa = os.path.join(td, f"fips_{label}.prism")
        with open(sf, "wb") as f:
            f.write(payload)
        rc_c, out_c, _ = _run_prism_affined(["c", "--level", "1", "-y", sf, sa])
        assert rc_c == 0, f"FIPS compress failed ({label}): {out_c}"
        rc_t, out_t, _ = _run_prism_affined(["t", sa, "--sha256"])
        assert rc_t == 0, f"FIPS verify failed ({label}): {out_t}"
        vj = next((_json.loads(ln.split("\t", 1)[1]) for ln in out_t.splitlines() if ln.startswith("VERIFY_JSON\t")), {})
        want = _hashlib.sha256(payload).hexdigest()
        assert vj.get("sha256") == want, f"SHA-256 FIPS mismatch ({label}): got={vj.get('sha256')} want={want}"

    # BUCKET_STORE raw bit-flip MUST fail with rc != 0 (0 crash!)
    bs_dir = os.path.join(td, "bs_flip_dir")
    os.makedirs(bs_dir, exist_ok=True)
    with open(os.path.join(bs_dir, "incomp.bin"), "wb") as f:
        f.write(os.urandom(2 * 1024 * 1024))
    bs_arc = os.path.join(td, "bs_flip.prism")
    bs_bad = os.path.join(td, "bs_flip_bad.prism")
    rc_bsc, _, _ = _run_prism_affined(["c", "--level", "5", "-y", bs_dir, bs_arc])
    assert rc_bsc == 0, "BUCKET_STORE compress failed"
    raw_bs = bytearray(open(bs_arc, "rb").read())
    raw_bs[len(raw_bs) - 64] ^= 0x80
    open(bs_bad, "wb").write(raw_bs)
    rc_bt, _, _ = _run_prism_affined(["t", bs_bad, "--sha256"])
    rc_bd, _, _ = _run_prism_affined(["d", bs_bad, os.path.join(td, "bs_bad_ext"), "-y"])
    assert rc_bt != 0 and rc_bd != 0, f"BUCKET_STORE bit-flip was NOT rejected! t={rc_bt} d={rc_bd}"

    results["fast_unified_l2_single_repack"] = {
        "ok": True,
        "orig_bytes": len(big_txt),
        "comp_bytes": os.path.getsize(os.path.join(td, "fast_l2_bg.prism")),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 3. GPU info + --device gpu vs --device cpu bit-exact round-trip (stride + RGBA + float32)
    t0 = time.perf_counter()
    rc_gi, gi_out, _ = _run_prism_affined(["gpu-info"])
    assert rc_gi == 0, f"prism gpu-info failed: {gi_out}"
    gi = json.loads(gi_out.strip().splitlines()[-1])
    for k in ("available", "name", "vram_mb", "compute_units", "unified"):
        assert k in gi, f"gpu-info missing key {k}: {gi}"

    # Build 4.5 MiB stride-16, 4.5 MiB smooth RGBA, and 4.5 MiB smooth float32 files to exercise all GPU kernels
    import math
    import struct
    g_stride = os.path.join(td, "gpu_stride16.bin")
    n_rec = (4 * 1024 * 1024 + 512 * 1024) // 16
    buf_s = bytearray(n_rec * 16)
    for idx in range(n_rec):
        struct.pack_into("<QII", buf_s, idx * 16, 1_000_000_000 + idx * 17, idx * 3, (idx * 7) & 0xFFFF)
    open(g_stride, "wb").write(buf_s)

    g_rgba = os.path.join(td, "gpu_rgba.raw")
    n_px = (4 * 1024 * 1024 + 512 * 1024) // 4
    buf_rgba = bytearray(n_px * 4)
    for idx in range(n_px):
        o = idx * 4
        v = (idx >> 2) & 0xFF
        buf_rgba[o] = v
        buf_rgba[o + 1] = (v + 12) & 0xFF
        buf_rgba[o + 2] = (v + 24) & 0xFF
        buf_rgba[o + 3] = 255
    open(g_rgba, "wb").write(buf_rgba)

    g_f32 = os.path.join(td, "gpu_float32.bin")
    n_f = (4 * 1024 * 1024 + 512 * 1024) // 4
    buf_f = bytearray(n_f * 4)
    for idx in range(n_f):
        struct.pack_into("<f", buf_f, idx * 4, 1.0 + 0.0001 * (idx & 1023) + 0.25 * math.sin(idx * 0.01))
    open(g_f32, "wb").write(buf_f)

    g_pcm = os.path.join(td, "gpu_pcm16.wav")
    pcm_frames = (4 * 1024 * 1024 + 512 * 1024) // 4
    pcm_bytes = pcm_frames * 4
    buf_pcm = bytearray(44 + pcm_bytes)
    buf_pcm[0:4] = b"RIFF"
    struct.pack_into("<I", buf_pcm, 4, 36 + pcm_bytes)
    buf_pcm[8:12] = b"WAVE"
    buf_pcm[12:16] = b"fmt "
    struct.pack_into("<IHHIIHH", buf_pcm, 16, 16, 1, 2, 44100, 44100 * 4, 4, 16)
    buf_pcm[36:40] = b"data"
    struct.pack_into("<I", buf_pcm, 40, pcm_bytes)
    for idx in range(pcm_frames):
        s_l = int(18000.0 * math.sin(idx * 0.03))
        s_r = int(16000.0 * math.cos(idx * 0.025))
        struct.pack_into("<hh", buf_pcm, 44 + idx * 4, s_l, s_r)
    open(g_pcm, "wb").write(buf_pcm)

    # 4.5 MiB synthetic ARM64 ELF & SPARC ELF to verify GPU==CPU bit-exact BCJ parity
    g_arm64 = os.path.join(td, "gpu_arm64.elf")
    arm_sz = 4 * 1024 * 1024 + 512 * 1024
    buf_arm = bytearray(arm_sz)
    buf_arm[0:8] = b"\x7fELF\x02\x01\x01\x00"
    struct.pack_into("<H", buf_arm, 16, 2)    # ET_EXEC
    struct.pack_into("<H", buf_arm, 18, 183)  # EM_AARCH64
    for idx in range(16, arm_sz // 4):
        m = idx & 7
        if m == 0:
            instr = 0x94000000 | ((idx * 3 + 17) & 0x03FFFFFF)  # BL
        elif m == 1:
            instr = 0x90000000 | ((idx & 0x1F) << 0) | (((idx * 5) & 0x3) << 29) | (((idx * 7) & 0x7FFFF) << 5)  # ADRP
        else:
            instr = 0xD503201F  # NOP
        struct.pack_into("<I", buf_arm, idx * 4, instr)
    open(g_arm64, "wb").write(buf_arm)

    g_sparc = os.path.join(td, "gpu_sparc.elf")
    sparc_sz = 4 * 1024 * 1024 + 512 * 1024
    buf_sparc = bytearray(sparc_sz)
    buf_sparc[0:8] = b"\x7fELF\x02\x02\x01\x00"
    struct.pack_into(">H", buf_sparc, 16, 2)  # ET_EXEC
    struct.pack_into(">H", buf_sparc, 18, 2)  # EM_SPARC
    for idx in range(16, sparc_sz // 4):
        if (idx & 3) == 0:
            instr = 0x40000000 | ((idx * 5 + 11) & 0x3FFFFFFF)  # CALL
        else:
            instr = 0x01000000  # NOP
        struct.pack_into(">I", buf_sparc, idx * 4, instr)
    open(g_sparc, "wb").write(buf_sparc)

    # 16 MiB+ synthetic repeatable corpus to exercise gear_mask_scan (cdc_encode / lrm_encode) on GPU
    g_gear = os.path.join(td, "gpu_gear16m.bin")
    import random as _rnd
    _rng = _rnd.Random(20903)
    _blk_a = _rng.randbytes(4096)
    _blk_b = b"PRISM_GEAR_SCAN_TEST_BLOCK_" * 150
    _blk_b = _blk_b[:4096]
    _buf_g = bytearray()
    for _i in range(4200):  # ~17.2 MiB > 16 MiB iGPU threshold
        if (_i & 3) == 0:
            _buf_g.extend(_blk_a)
        elif (_i & 3) == 1:
            _buf_g.extend(_blk_b)
        else:
            _buf_g.extend(bytes((_j + _i * 13) & 0x7F for _j in range(4096)))
    open(g_gear, "wb").write(_buf_g)

    total_gpu_orig = 0
    total_gpu_comp = 0
    for tag, src_p in [("stride", g_stride), ("rgba", g_rgba), ("f32", g_f32), ("pcm16", g_pcm), ("arm64", g_arm64), ("sparc", g_sparc), ("gear16m", g_gear)]:
        arc_cpu = os.path.join(td, f"gpu_{tag}_cpu.prism")
        rc1, o1, _ = _run_prism_affined(["c", "--level", "5", "--threads", "4", "--device", "cpu", "-y", src_p, arc_cpu])
        assert rc1 == 0, f"cpu {tag} compress failed: {o1}"
        cpu_bytes = open(arc_cpu, "rb").read()
        src_sha = _sha256_file(src_p)
        for mode_label, extra_env in [("igpu", None), ("discrete", {"PRISM_GPU_FORCE_DISCRETE": "1"})]:
            arc_gpu = os.path.join(td, f"gpu_{tag}_{mode_label}.prism")
            out_gpu = os.path.join(td, f"gpu_{tag}_{mode_label}_dec.bin")
            env_g = os.environ.copy()
            if extra_env:
                env_g.update(extra_env)
            else:
                env_g.pop("PRISM_GPU_FORCE_DISCRETE", None)
            rc2 = subprocess.run([PRISM_EXE, "c", "--level", "5", "--threads", "4", "--device", "gpu", "-y", src_p, arc_gpu], env=env_g, capture_output=True, text=True)
            assert rc2.returncode == 0, f"gpu({mode_label}) {tag} compress failed: {rc2.stdout}{rc2.stderr}"
            assert open(arc_gpu, "rb").read() == cpu_bytes, f"GPU({mode_label}) vs CPU {tag} archive MUST be bit-exact identical!"
            rc3 = subprocess.run([PRISM_EXE, "d", "--device", "gpu", "--threads", "4", "-y", arc_gpu, out_gpu], env=env_g, capture_output=True, text=True)
            assert rc3.returncode == 0, f"gpu({mode_label}) {tag} decompress failed: {rc3.stdout}{rc3.stderr}"
            assert _sha256_file(out_gpu) == src_sha, f"GPU({mode_label}) {tag} round-trip SHA-256 mismatch!"
        total_gpu_orig += os.path.getsize(src_p)
        total_gpu_comp += len(cpu_bytes)

    results["gpu_opencl_bitexact"] = {
        "ok": True,
        "orig_bytes": total_gpu_orig,
        "comp_bytes": total_gpu_comp,
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 4. QA regression tests: --help exit 0, invalid --device exit 1, Unicode paths
    t0 = time.perf_counter()
    for hf in ("--help", "-h"):
        rc_h, o_h, _ = _run_prism_affined([hf])
        assert rc_h == 0, f"{hf} must exit 0, got {rc_h}: {o_h}"
    uni_dir = os.path.join(td, "tëst folder 日本語")
    os.makedirs(os.path.join(uni_dir, "подпапка"), exist_ok=True)
    uni_f1 = os.path.join(uni_dir, "café_file.txt")
    uni_f2 = os.path.join(uni_dir, "подпапка", "データ.bin")
    open(uni_f1, "wb").write(b"Hello Unicode world! " * 200)
    open(uni_f2, "wb").write(bytes(range(256)) * 64)
    uni_arc = os.path.join(td, "uni arc 日本語.prism")
    uni_out = os.path.join(td, "out_ext 日本語")
    rc_bad, o_bad, e_bad = _run_prism_affined(["c", uni_f1, os.path.join(td, "bad_dev.prism"), "--device", "foo", "-y"])
    assert rc_bad == 1, f"invalid --device foo must exit 1, got {rc_bad}: {o_bad}{e_bad}"
    rc_miss, o_miss, e_miss = _run_prism_affined(["c", uni_f1, os.path.join(td, "bad_dev2.prism"), "--device"])
    assert rc_miss == 1, f"missing --device value must exit 1, got {rc_miss}: {o_miss}{e_miss}"
    rc_uc, o_uc, e_uc = _run_prism_affined(["c", "--level", "5", "-y", uni_dir, uni_arc])
    assert rc_uc == 0, f"unicode compress failed: {o_uc}{e_uc}"
    rc_ut, o_ut, e_ut = _run_prism_affined(["t", "--sha256", uni_arc])
    assert rc_ut == 0, f"unicode verify failed: {o_ut}{e_ut}"
    rc_ui, o_ui, e_ui = _run_prism_affined(["i", uni_arc])
    assert rc_ui == 0, f"unicode info failed: {o_ui}{e_ui}"
    rc_ul, o_ul, e_ul = _run_prism_affined(["l", uni_arc])
    assert rc_ul == 0, f"unicode list failed: {o_ul}{e_ul}"
    rc_ud, o_ud, e_ud = _run_prism_affined(["d", "-y", uni_arc, uni_out])
    assert rc_ud == 0, f"unicode decompress failed: {o_ud}{e_ud}"
    assert _sha256_file(os.path.join(uni_out, "café_file.txt")) == _sha256_file(uni_f1)
    assert _sha256_file(os.path.join(uni_out, "подпапка", "データ.bin")) == _sha256_file(uni_f2)
    results["cli_qa_unicode_device_help"] = {
        "ok": True,
        "orig_bytes": os.path.getsize(uni_f1) + os.path.getsize(uni_f2),
        "comp_bytes": os.path.getsize(uni_arc),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    return results


def _suite_h_iter6_formats(td: str) -> dict:
    """Verify FMT_SOURCEMAP (15) and FMT_PE_SPLIT (16) bit-exact roundtrip & compression ratio."""
    results = {}

    # 1. FMT_SOURCEMAP roundtrip (>= 64 KiB JS .map with VLQ mappings + sourcesContent + escapes)
    t0 = time.perf_counter()
    sm_src = os.path.join(td, "bundle.js.map")
    sm_arc = os.path.join(td, "bundle.js.map.prism")
    sm_out = os.path.join(td, "bundle.js.map.out")
    vlq_seg = ";AAAA,SAAS,CAAC,GAAG,IAAI,CAAC,IAAI,GAAG,CAAC,EAAE,MAAM,CAAC,IAAI,CAAC"
    mappings_val = (vlq_seg * 600)
    js_unit = (
        'export function compute(x) { const msg = "value=\\\\\\"" + x + "\\\\"; '
        'return msg.length > 0 ? x * 2 + 1 : 0; }\\n'
    )
    src_entries = [json.dumps((js_unit * 40) + f"// src {i}\n") for i in range(8)]
    sources_arr = ", ".join(f'"src/mod_{i}.js"' for i in range(8))
    sm_payload = (
        '{\n  "version": 3,\n  "file": "bundle.js",\n'
        f'  "sources": [{sources_arr}],\n'
        '  "names": ["compute", "msg", "length"],\n'
        f'  "mappings": "{mappings_val}",\n'
        f'  "sourcesContent": [{", ".join(src_entries)}]\n}}\n'
    ).encode("utf-8")
    assert len(sm_payload) >= 65536, f"Expected >= 64 KiB sourcemap, got {len(sm_payload)}"
    open(sm_src, "wb").write(sm_payload)
    rc, out, _ = _run_prism_affined(["c", "--level", "5", "--threads", "2", "-y", sm_src, sm_arc])
    assert rc == 0, f"sourcemap compress failed: {out}"
    rc, out, _ = _run_prism_affined(["t", "--sha256", sm_arc])
    assert rc == 0, f"sourcemap verify failed: {out}"
    rc, out, _ = _run_prism_affined(["x", "-y", sm_arc, sm_out])
    assert rc == 0, f"sourcemap extract failed: {out}"
    assert _sha256_file(sm_src) == _sha256_file(sm_out), "sourcemap SHA-256 mismatch!"
    sm_comp = os.path.getsize(sm_arc)
    assert sm_comp < len(sm_payload) * 0.15, f"sourcemap compression too weak: {len(sm_payload)} -> {sm_comp}"
    results["fmt_sourcemap_roundtrip"] = {
        "ok": True,
        "orig_bytes": len(sm_payload),
        "comp_bytes": sm_comp,
        "ratio_pct": round(sm_comp * 100.0 / len(sm_payload), 2),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 2. FMT_PE_SPLIT roundtrip on a copy of prism.exe
    t0 = time.perf_counter()
    pe_src = os.path.join(td, "sample_prism.exe")
    pe_arc = os.path.join(td, "sample_prism.exe.prism")
    pe_out = os.path.join(td, "sample_prism.exe.out")
    shutil.copy2(PRISM_EXE, pe_src)
    pe_orig = os.path.getsize(pe_src)
    rc, out, _ = _run_prism_affined(["c", "--level", "5", "--threads", "2", "-y", pe_src, pe_arc])
    assert rc == 0, f"pe_split compress failed: {out}"
    rc, out, _ = _run_prism_affined(["t", "--sha256", pe_arc])
    assert rc == 0, f"pe_split verify failed: {out}"
    rc, out, _ = _run_prism_affined(["x", "-y", pe_arc, pe_out])
    assert rc == 0, f"pe_split extract failed: {out}"
    assert _sha256_file(pe_src) == _sha256_file(pe_out), "pe_split SHA-256 mismatch!"
    pe_comp = os.path.getsize(pe_arc)
    assert pe_comp < pe_orig, f"pe_split did not compress: {pe_orig} -> {pe_comp}"
    results["fmt_pe_split_roundtrip"] = {
        "ok": True,
        "orig_bytes": pe_orig,
        "comp_bytes": pe_comp,
        "ratio_pct": round(pe_comp * 100.0 / pe_orig, 2),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 3. FMT_PNG_PREFLATE roundtrip (>= 64 KiB multi-IDAT RGB PNG, zlib level 6)
    import zlib
    t0 = time.perf_counter()
    png_src = os.path.join(td, "sample_multi_idat.png")
    w, h = 1024, 512
    raw_scanlines = bytearray()
    for y in range(h):
        raw_scanlines.append(1)  # Sub filter
        tx = y & 63
        prev_r = prev_g = prev_b = 0
        for x in range(w):
            sx = x & 63
            tile = (x >> 6) ^ (y >> 6)
            r = ((sx * 4 + tx * 2 + (tile & 7) * 17) ^ ((sx * tx) >> 3)) & 0xFF
            g = ((sx * 2 + tx * 4 + (tile & 15) * 11) + ((sx ^ tx) << 1)) & 0xFF
            b = (((sx + tx) * 3 + (tile & 3) * 29) & 0xFF)
            raw_scanlines.extend(((r - prev_r) & 0xFF, (g - prev_g) & 0xFF, (b - prev_b) & 0xFF))
            prev_r, prev_g, prev_b = r, g, b
    zdata = zlib.compress(bytes(raw_scanlines), level=6)

    def _png_chunk(ctype: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + ctype + data + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    png_parts = [b"\x89PNG\r\n\x1a\n", _png_chunk(b"IHDR", ihdr), _png_chunk(b"tEXt", b"Comment\x00prism-iter7")]
    for off in range(0, len(zdata), 16384):
        png_parts.append(_png_chunk(b"IDAT", zdata[off:off + 16384]))
    png_parts.append(_png_chunk(b"IEND", b""))
    png_bytes = b"".join(png_parts)
    with open(png_src, "wb") as f:
        f.write(png_bytes)
    png_orig = len(png_bytes)
    assert png_orig >= 65536, f"test PNG too small: {png_orig}"
    png_comp_l5 = 0
    png_comp_l9 = 0
    for lvl in (5, 9):
        png_arc = os.path.join(td, f"sample_multi_idat_l{lvl}.prism")
        png_out = os.path.join(td, f"sample_multi_idat_l{lvl}.out.png")
        rc, out, _ = _run_prism_affined(["c", "--level", str(lvl), "--threads", "2", "-y", png_src, png_arc])
        assert rc == 0, f"png_preflate L{lvl} compress failed: {out}"
        with open(png_arc, "rb") as af:
            assert b"PSFP\x11" in af.read(64), f"FMT_PNG_PREFLATE (17) did not activate at L{lvl}"
        rc, out, _ = _run_prism_affined(["t", "--sha256", png_arc])
        assert rc == 0, f"png_preflate L{lvl} verify failed: {out}"
        rc, out, _ = _run_prism_affined(["x", "-y", png_arc, png_out])
        assert rc == 0, f"png_preflate L{lvl} extract failed: {out}"
        assert _sha256_file(png_src) == _sha256_file(png_out), f"png_preflate L{lvl} SHA-256 mismatch!"
        csz = os.path.getsize(png_arc)
        assert csz < png_orig * 0.85, f"png_preflate L{lvl} compression too weak: {png_orig} -> {csz}"
        if lvl == 5:
            png_comp_l5 = csz
        else:
            png_comp_l9 = csz
    results["fmt_png_preflate_roundtrip"] = {
        "ok": True,
        "orig_bytes": png_orig,
        "comp_bytes": png_comp_l9,
        "comp_bytes_l5": png_comp_l5,
        "ratio_pct": round(png_comp_l9 * 100.0 / png_orig, 2),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 33. Parallel per-file PSFP inside directory archives (PNG + .map + PE/EXE + text) at L5 and L9
    t0 = time.perf_counter()
    psfp_dir = os.path.join(td, "dir_psfp_src")
    os.makedirs(os.path.join(psfp_dir, "assets"), exist_ok=True)
    os.makedirs(os.path.join(psfp_dir, "dist"), exist_ok=True)
    os.makedirs(os.path.join(psfp_dir, "bin"), exist_ok=True)

    p_tex_a = os.path.join(psfp_dir, "assets", "tex_a.png")
    with open(p_tex_a, "wb") as f:
        f.write(png_bytes)

    raw_b = bytearray()
    for y in range(512):
        raw_b.append(2)  # Up filter
        for x in range(1024):
            sx = x & 63
            ty = y & 63
            tile = (x >> 6) * 7 + (y >> 6) * 13
            v = ((sx * 5 + ty * 3 + tile * 17) ^ ((sx * ty) >> 2)) & 0xFF
            g = ((sx * 7 + ty * 2 + tile * 29) ^ ((sx + 1) * (ty + 3) >> 3)) & 0xFF
            b = ((sx * 3 + ty * 9 + tile * 11) + (sx ^ ty)) & 0xFF
            raw_b.extend((v, g, b))
    zdata_b = zlib.compress(bytes(raw_b), level=6)
    png_b_parts = [b"\x89PNG\r\n\x1a\n", _png_chunk(b"IHDR", struct.pack(">IIBBBBB", 1024, 512, 8, 2, 0, 0, 0))]
    for off in range(0, len(zdata_b), 16384):
        png_b_parts.append(_png_chunk(b"IDAT", zdata_b[off:off + 16384]))
    png_b_parts.append(_png_chunk(b"IEND", b""))
    p_tex_b = os.path.join(psfp_dir, "assets", "tex_b.png")
    with open(p_tex_b, "wb") as f:
        f.write(b"".join(png_b_parts))

    mappings_str = ";".join(["AAAA,SAAS,CAAC,GAAG,OAAO,KAAK,CAAC,QAAQ" * 4 for _ in range(900)])
    src_content = "export function renderFrame(ctx, dt) { return ctx.width * dt + Math.sin(dt); }\\n" * 600
    smap_obj = (
        '{"version":3,"file":"bundle.js","sources":["src/index.ts"],"sourcesContent":["'
        + src_content
        + '"],"names":["renderFrame","ctx","dt"],"mappings":"'
        + mappings_str
        + '"}'
    )
    p_map = os.path.join(psfp_dir, "dist", "bundle.js.map")
    with open(p_map, "wb") as f:
        f.write(smap_obj.encode("utf-8"))

    p_pe = os.path.join(psfp_dir, "bin", "native_tool.exe")
    if os.path.isfile(PRISM_EXE):
        shutil.copy2(PRISM_EXE, p_pe)
    else:
        with open(p_pe, "wb") as f:
            f.write(b"MZ" + b"\x00" * 65534)

    p_txt = os.path.join(psfp_dir, "readme.txt")
    with open(p_txt, "wb") as f:
        f.write(b"PRISM v2.1.0 per-file PSFP directory archive test.\n" * 500)

    rel_files = [
        "assets/tex_a.png",
        "assets/tex_b.png",
        "dist/bundle.js.map",
        "bin/native_tool.exe",
        "readme.txt",
    ]
    orig_shas = {r: _sha256_file(os.path.join(psfp_dir, r)) for r in rel_files}
    orig_total = sum(os.path.getsize(os.path.join(psfp_dir, r)) for r in rel_files)
    assert os.path.getsize(p_tex_a) >= 65536
    assert os.path.getsize(p_tex_b) >= 65536
    assert os.path.getsize(p_map) >= 65536

    dir_comp_l5 = 0
    dir_comp_l9 = 0
    for lvl in (5, 9):
        d_arc = os.path.join(td, f"dir_psfp_l{lvl}.prism")
        d_ext = os.path.join(td, f"dir_psfp_l{lvl}_ext")
        x1_png = os.path.join(td, f"dir_psfp_l{lvl}_x1.png")
        x1_map = os.path.join(td, f"dir_psfp_l{lvl}_x1.map")
        rc, out, _ = _run_prism_affined(["c", "--level", str(lvl), "--threads", "4", "-y", psfp_dir, d_arc])
        assert rc == 0, f"dir_per_file_psfp L{lvl} compress failed: {out}"
        rc, out, _ = _run_prism_affined(["t", "--sha256", d_arc])
        assert rc == 0, f"dir_per_file_psfp L{lvl} verify failed: {out}"
        rc, out, _ = _run_prism_affined(["l", d_arc])
        assert rc == 0 and "assets/tex_a.png" in out and "dist/bundle.js.map" in out, f"dir_per_file_psfp L{lvl} list failed: {out}"
        rc, out, _ = _run_prism_affined(["d", d_arc, d_ext, "-y"])
        assert rc == 0, f"dir_per_file_psfp L{lvl} extract failed: {out}"
        for r in rel_files:
            ep = os.path.join(d_ext, r)
            assert os.path.isfile(ep), f"dir_per_file_psfp L{lvl} missing {r}"
            assert _sha256_file(ep) == orig_shas[r], f"dir_per_file_psfp L{lvl} SHA-256 mismatch on {r}"
        rc, out, _ = _run_prism_affined(["x1", d_arc, "assets/tex_a.png", x1_png, "-y"])
        assert rc == 0 and _sha256_file(x1_png) == orig_shas["assets/tex_a.png"], f"dir_per_file_psfp L{lvl} x1 png failed: {out}"
        rc, out, _ = _run_prism_affined(["x1", d_arc, "dist/bundle.js.map", x1_map, "-y"])
        assert rc == 0 and _sha256_file(x1_map) == orig_shas["dist/bundle.js.map"], f"dir_per_file_psfp L{lvl} x1 map failed: {out}"
        csz = os.path.getsize(d_arc)
        assert csz < orig_total * 0.70, f"dir_per_file_psfp L{lvl} compression too weak: {orig_total} -> {csz}"
        if lvl == 5:
            dir_comp_l5 = csz
        else:
            dir_comp_l9 = csz

    results["dir_per_file_psfp_roundtrip"] = {
        "ok": True,
        "orig_bytes": orig_total,
        "comp_bytes": dir_comp_l9,
        "comp_bytes_l5": dir_comp_l5,
        "ratio_pct": round(dir_comp_l9 * 100.0 / orig_total, 2),
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    # 34. CLI -l alias matches --level 1 and --level 9 and rejects missing value
    t0 = time.perf_counter()
    cli_src = p_txt
    cli_orig = os.path.getsize(cli_src)
    cli_sizes = {}
    for lvl in (1, 9):
        a_long = os.path.join(td, f"cli_long_l{lvl}.prism")
        a_short = os.path.join(td, f"cli_short_l{lvl}.prism")
        rc1, o1, _ = _run_prism_affined(["c", cli_src, a_long, "--level", str(lvl), "--threads", "2", "-y"])
        rc2, o2, _ = _run_prism_affined(["c", cli_src, a_short, "-l", str(lvl), "--threads", "2", "-y"])
        assert rc1 == 0, f"--level {lvl} compress failed: {o1}"
        assert rc2 == 0, f"-l {lvl} compress failed: {o2}"
        assert os.path.getsize(a_short) == os.path.getsize(a_long), (
            f"-l {lvl} size mismatch vs --level {lvl}: {os.path.getsize(a_short)} != {os.path.getsize(a_long)}"
        )
        rc_t, o_t, _ = _run_prism_affined(["t", "--sha256", a_short])
        assert rc_t == 0, f"-l {lvl} verify failed: {o_t}"
        cli_sizes[f"l{lvl}"] = os.path.getsize(a_short)
    rc_miss, _, _ = _run_prism_affined(["c", cli_src, os.path.join(td, "cli_miss.prism"), "-l"])
    assert rc_miss != 0, "Expected non-zero exit when -l is missing its level value"
    results["cli_short_level_alias"] = {
        "ok": True,
        "orig_bytes": cli_orig,
        "comp_bytes": cli_sizes["l9"],
        "comp_bytes_l1": cli_sizes["l1"],
        "comp_bytes_l9": cli_sizes["l9"],
        "enc_ms": round((time.perf_counter() - t0) * 1000.0, 1),
    }

    return results


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--save-baseline", action="store_true")
    ap.add_argument("--baseline", default=DEFAULT_BASELINE)
    ap.add_argument("--workers", type=int, default=max(1, (os.cpu_count() or 4) - 2))
    args = ap.parse_args()

    print(f"Running full_tests.py (workers={args.workers}, cpu={detect_cpu_info()})...", flush=True)
    td = tempfile.mkdtemp(prefix="prism_full_tests_")
    t_all = time.perf_counter()
    try:
        all_res = {}
        all_res.update(_suite_a_cli_edge_cases(td))
        all_res.update(_suite_b_single_core_parallel(td, args.workers))
        all_res.update(_suite_c_media_throughput(td))
        all_res.update(_suite_d_integration())
        all_res.update(_suite_e_telemetry_and_corruption(td))
        all_res.update(_suite_f_streaming_repack(td))
        all_res.update(_suite_g_fast_unified(td))
        all_res.update(_suite_h_iter6_formats(td))
    finally:
        shutil.rmtree(td, ignore_errors=True)

    total_ms = round((time.perf_counter() - t_all) * 1000.0, 1)
    print(f"\nCompleted {len(all_res)} tests in {total_ms} ms:")
    for k in sorted(all_res):
        r = all_res[k]
        ram_s = f" | {r['peak_ram_mb']:5.1f} MB RAM" if r.get("peak_ram_mb") else ""
        print(f"  {k:26s} | ok={r['ok']} | {r['orig_bytes']:8d} -> {r['comp_bytes']:8d} | {r['enc_ms']:7.1f} ms{ram_s}")

    if args.save_baseline:
        with open(args.baseline, "w", encoding="utf-8") as f:
            json.dump({"total_ms": total_ms, "tests": all_res}, f, indent=2)
        print(f"\nSaved baseline to {args.baseline}")
        return

    if os.path.isfile(args.baseline):
        with open(args.baseline, "r", encoding="utf-8") as f:
            base = json.load(f).get("tests", {})
        regressions = []
        for k, r in all_res.items():
            b = base.get(k)
            if not b:
                continue
            if k == "codec_exec_x86" and r.get("orig_bytes") and b.get("orig_bytes") and r["orig_bytes"] != b["orig_bytes"]:
                r_pct = r.get("ratio_pct", (r["comp_bytes"] / r["orig_bytes"]) * 100.0)
                b_pct = b.get("ratio_pct", (b["comp_bytes"] / b["orig_bytes"]) * 100.0)
                if r_pct > b_pct + 0.5:
                    regressions.append(f"RATIO REGRESSION {k}: {b_pct:.2f}% -> {r_pct:.2f}%")
            elif r["comp_bytes"] > b["comp_bytes"] * 1.01 + 64:
                regressions.append(f"SIZE REGRESSION {k}: {b['comp_bytes']} -> {r['comp_bytes']}")
            if r["enc_ms"] > max(b["enc_ms"] * 1.35, b["enc_ms"] + 500):
                print(f"  [WARN] {k} slower: {b['enc_ms']} ms -> {r['enc_ms']} ms")
        if regressions:
            for msg in regressions:
                print("ERROR:", msg)
            sys.exit(1)
        print("\nBaseline comparison: 0 regressions!")


if __name__ == "__main__":
    main()
