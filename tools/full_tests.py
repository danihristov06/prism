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
            if r["comp_bytes"] > b["comp_bytes"] * 1.01 + 64:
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
