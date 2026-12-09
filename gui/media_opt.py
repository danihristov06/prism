"""Smart Media Optimization for PRISM Studio (JXL / WebP Lossless Images + AV1 / HEVC Video)."""

from concurrent.futures import ThreadPoolExecutor, as_completed
import json
import os
import shutil
import subprocess
import threading
import time
from typing import Callable, Optional

import sys
_ROOT_DIR = (
    os.path.dirname(sys.executable)
    if getattr(sys, "frozen", False)
    else os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
)
NATIVE_OPT_DIR = os.path.join(_ROOT_DIR, "deps", "native_opt")
MANIFEST_NAME = "__prism_media_manifest__.json"
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
_SUBPROC_FLAGS = _NO_WINDOW | getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0)
_CAP_LOCK = threading.Lock()
_CAP_CACHE: Optional[dict] = None
_ACTIVE_PROCS_LOCK = threading.Lock()
_ACTIVE_PROCS: set[subprocess.Popen] = set()

_VIDEO_EXTS = {".mp4", ".mov", ".mkv", ".avi", ".m4v"}
_AUDIO_EXTS = {".wav", ".aiff", ".aif", ".flac", ".mp3", ".m4a", ".ogg", ".opus", ".aac"}


def cancel_active_media_procs() -> None:
    """Terminate all active media transcoding subprocesses immediately."""
    with _ACTIVE_PROCS_LOCK:
        procs = list(_ACTIVE_PROCS)
    for p in procs:
        try:
            p.terminate()
            p.kill()
        except Exception:
            pass


def _run_cancellable(cmd: list[str], cancel_check: Optional[Callable[[], bool]] = None) -> int:
    """Run a subprocess while registering it for immediate cancellation."""
    if cancel_check and cancel_check():
        return -1
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, creationflags=_SUBPROC_FLAGS)
    with _ACTIVE_PROCS_LOCK:
        _ACTIVE_PROCS.add(proc)
    try:
        while proc.poll() is None:
            if cancel_check and cancel_check():
                try:
                    proc.terminate()
                    proc.kill()
                except Exception:
                    pass
                return -1
            try:
                proc.wait(timeout=0.15)
            except subprocess.TimeoutExpired:
                pass
        return proc.returncode if proc.returncode is not None else -1
    finally:
        with _ACTIVE_PROCS_LOCK:
            _ACTIVE_PROCS.discard(proc)


class _MediaProgressTracker:
    """Thread-safe live progress, speed, ratio, and ETA tracker for media tasks."""

    def __init__(
        self,
        task_label: str,
        total_count: int,
        total_bytes: int,
        stats_cb: Optional[Callable[[dict], None]] = None,
        progress_cb: Optional[Callable[[int, str], None]] = None,
    ):
        self.task_label = task_label
        self.total_count = max(0, total_count)
        self.total_bytes = max(0, total_bytes)
        self.stats_cb = stats_cb
        self.progress_cb = progress_cb
        self.t0 = time.perf_counter()
        self.done_count = 0
        self.converted_count = 0
        self.skipped_count = 0
        self.processed_bytes = 0
        self.out_bytes = 0
        self.last_msg = f"{task_label}..."
        self._lock = threading.Lock()
        self._samples: list[tuple[float, int]] = [(self.t0, 0)]
        self._stop = threading.Event()
        self._hb_thread: Optional[threading.Thread] = None

    def start(self) -> None:
        self.emit()
        if self.stats_cb is not None:
            self._hb_thread = threading.Thread(target=self._heartbeat, daemon=True)
            self._hb_thread.start()

    def stop(self) -> None:
        self._stop.set()
        if self._hb_thread is not None:
            self._hb_thread.join(timeout=1.0)
            self._hb_thread = None

    def _heartbeat(self) -> None:
        while not self._stop.wait(0.5):
            self.emit()

    def record_file(self, orig_sz: int, new_sz: int, converted: bool, label: Optional[str] = None) -> None:
        with self._lock:
            now = time.perf_counter()
            self.done_count += 1
            if converted:
                self.converted_count += 1
            else:
                self.skipped_count += 1
            self.processed_bytes += max(0, orig_sz)
            self.out_bytes += max(0, new_sz)
            if label:
                self.last_msg = label
            self._samples.append((now, self.processed_bytes))
            while len(self._samples) > 2 and (now - self._samples[0][0]) > 3.5:
                self._samples.pop(0)
        self.emit()

    def emit(self, msg_override: Optional[str] = None) -> None:
        with self._lock:
            now = time.perf_counter()
            elapsed = max(0.01, now - self.t0)
            pct = int(self.done_count / self.total_count * 100) if self.total_count > 0 else 100
            pct = max(0, min(100, pct))
            speed_bps = 0.0
            if len(self._samples) >= 2:
                old_t, old_b = self._samples[0]
                dt = now - old_t
                if dt >= 0.25 and self.processed_bytes >= old_b:
                    speed_bps = (self.processed_bytes - old_b) / dt
            if speed_bps <= 0.0 and self.processed_bytes > 0:
                speed_bps = self.processed_bytes / elapsed
            eta_sec = (
                (self.total_bytes - self.processed_bytes) / speed_bps
                if (speed_bps > 0 and self.total_bytes > self.processed_bytes)
                else 0.0
            )
            ratio_pct = (
                round(self.out_bytes / self.processed_bytes * 100.0, 2)
                if self.processed_bytes > 0 and self.out_bytes > 0
                else 0.0
            )
            msg = msg_override or f"{self.last_msg} ({self.done_count}/{self.total_count})"
            payload = {
                "task": self.task_label,
                "pct": pct,
                "msg": msg,
                "elapsed": round(elapsed, 2),
                "orig_bytes": self.total_bytes,
                "processed_bytes": self.processed_bytes,
                "out_bytes": self.out_bytes,
                "ratio_pct": ratio_pct,
                "speed_bps": speed_bps,
                "eta_sec": round(eta_sec, 1),
                "done_count": self.done_count,
                "total_count": self.total_count,
                "converted_count": self.converted_count,
                "skipped_count": self.skipped_count,
            }
        if self.progress_cb:
            try:
                self.progress_cb(pct, msg)
            except Exception:
                pass
        if self.stats_cb:
            try:
                self.stats_cb(payload)
            except Exception:
                pass


def _find_tool(name: str, extra_dirs: tuple[str, ...] = ()) -> str:
    hit = shutil.which(name)
    if hit:
        return hit
    for d in extra_dirs:
        cand = os.path.join(d, f"{name}.exe" if os.name == "nt" and not name.endswith(".exe") else name)
        if os.path.isfile(cand):
            return cand
    return ""


def _probe_ffmpeg_encoder(ffmpeg: str, encoder: str) -> bool:
    if not ffmpeg or not encoder:
        return False
    try:
        res = subprocess.run(
            [
                ffmpeg, "-hide_banner", "-loglevel", "error",
                "-f", "lavfi", "-i", "color=c=black:s=256x256:d=0.1",
                "-pix_fmt", "yuv420p", "-frames:v", "2", "-c:v", encoder, "-f", "null", "-",
            ],
            capture_output=True, timeout=6, creationflags=_NO_WINDOW,
        )
        return res.returncode == 0
    except Exception:
        return False


def detect_media_capabilities(force: bool = False) -> dict:
    """Detect installed media tools (ffmpeg, cjxl/djxl) and fastest working AV1/HEVC encoder."""
    global _CAP_CACHE
    with _CAP_LOCK:
        if _CAP_CACHE is not None and not force:
            return dict(_CAP_CACHE)

        root_dir = _ROOT_DIR
        extra_list = [NATIVE_OPT_DIR, os.path.join(root_dir, "tools"), os.path.join(root_dir, "deps", "libjxl")]
        meipass = getattr(sys, "_MEIPASS", "")
        if meipass:
            extra_list.extend([os.path.join(meipass, "deps", "native_opt"), os.path.join(meipass, "deps", "libjxl")])
        extra = tuple(extra_list)
        ffmpeg = _find_tool("ffmpeg", extra)
        ffprobe = _find_tool("ffprobe", extra)
        if not ffprobe and ffmpeg:
            cand = os.path.join(os.path.dirname(ffmpeg), "ffprobe.exe" if os.name == "nt" else "ffprobe")
            if os.path.isfile(cand):
                ffprobe = cand
        cjxl = _find_tool("cjxl", extra)
        djxl = _find_tool("djxl", extra)
        ect = _find_tool("ect", extra)
        try:
            import PIL  # noqa: F401
            pillow_ok = True
        except ImportError:
            pillow_ok = False

        best_enc = ""
        best_codec = ""
        hw_accel = False
        if ffmpeg:
            candidates = [
                ("av1_nvenc", "av1", True),
                ("av1_qsv", "av1", True),
                ("av1_amf", "av1", True),
                ("hevc_nvenc", "hevc", True),
                ("hevc_qsv", "hevc", True),
                ("hevc_amf", "hevc", True),
                ("libx265", "hevc", False),
                ("libaom-av1", "av1", False),
            ]
            for enc, codec, is_hw in candidates:
                if _probe_ffmpeg_encoder(ffmpeg, enc):
                    best_enc = enc
                    best_codec = codec
                    hw_accel = is_hw
                    break

        webp_ok = bool(ffmpeg and _probe_ffmpeg_encoder(ffmpeg, "libwebp"))
        lossless_vid_enc = ""
        if ffmpeg:
            for lenc in ("libx265", "libx264", "ffv1"):
                if _probe_ffmpeg_encoder(ffmpeg, lenc):
                    lossless_vid_enc = lenc
                    break
        caps = {
            "ffmpeg": ffmpeg,
            "ffprobe": ffprobe,
            "cjxl": cjxl,
            "djxl": djxl,
            "ect": ect,
            "pillow_available": pillow_ok,
            "native_available": bool(pillow_ok or ect),
            "lossless_video_encoder": lossless_vid_enc,
            "native_tools": {
                "ect": {
                    "installed": bool(ect),
                    "managed": os.path.isfile(os.path.join(NATIVE_OPT_DIR, "ect.exe")),
                    "path": ect,
                },
            },
            "jxl_available": bool(cjxl and djxl),
            "webp_available": webp_ok,
            "best_video_encoder": best_enc,
            "best_video_codec": best_codec,
            "hw_accel": hw_accel,
        }
        _CAP_CACHE = caps
        return dict(caps)


def _download_github_exe(repo: str, asset_match: Callable[[str], bool], exe_name: str) -> str:
    import urllib.request
    import zipfile
    import tempfile

    os.makedirs(NATIVE_OPT_DIR, exist_ok=True)
    api_url = f"https://api.github.com/repos/{repo}/releases/latest"
    req = urllib.request.Request(api_url, headers={"User-Agent": "PRISM-Studio/2.0", "Accept": "application/vnd.github+json"})
    with urllib.request.urlopen(req, timeout=20) as resp:
        rel = json.loads(resp.read().decode("utf-8"))
    dl_url = ""
    for asset in rel.get("assets", []):
        name = str(asset.get("name", ""))
        if asset_match(name.lower()):
            dl_url = str(asset.get("browser_download_url", ""))
            break
    if not dl_url:
        raise RuntimeError(f"No matching Windows release asset found for {repo}")

    tmp_zip = os.path.join(tempfile.gettempdir(), f"prism_{exe_name}.zip")
    try:
        dl_req = urllib.request.Request(dl_url, headers={"User-Agent": "PRISM-Studio/2.0"})
        with urllib.request.urlopen(dl_req, timeout=60) as resp, open(tmp_zip, "wb") as out_f:
            shutil.copyfileobj(resp, out_f)
        dest_exe = os.path.join(NATIVE_OPT_DIR, exe_name)
        with zipfile.ZipFile(tmp_zip, "r") as zf:
            for member in zf.namelist():
                if member.lower().endswith("/" + exe_name.lower()) or member.lower() == exe_name.lower():
                    with zf.open(member) as src_f, open(dest_exe, "wb") as dst_f:
                        shutil.copyfileobj(src_f, dst_f)
                    return dest_exe
        raise RuntimeError(f"{exe_name} not found inside downloaded archive")
    finally:
        if os.path.exists(tmp_zip):
            try:
                os.remove(tmp_zip)
            except OSError:
                pass


def install_native_tool(tool_id: str) -> dict:
    """Download and install optional native lossless image optimizer (ECT) into deps/native_opt."""
    tid = str(tool_id).lower().strip()
    if tid in ("ect", "all"):
        _download_github_exe("fhanau/Efficient-Compression-Tool", lambda n: ("win64" in n or "windows" in n) and n.endswith(".zip"), "ect.exe")
    else:
        raise ValueError(f"Unknown native tool: {tid}")
    return detect_media_capabilities(force=True)


def uninstall_native_tool(tool_id: str) -> dict:
    """Uninstall managed native lossless image optimizer (ECT) from deps/native_opt."""
    tid = str(tool_id).lower().strip()
    if tid not in ("ect", "all"):
        raise ValueError(f"Unknown native tool: {tid}")
    exe = os.path.join(NATIVE_OPT_DIR, "ect.exe")
    if os.path.isfile(exe):
        os.remove(exe)
    if os.path.isdir(NATIVE_OPT_DIR) and not os.listdir(NATIVE_OPT_DIR):
        try:
            os.rmdir(NATIVE_OPT_DIR)
        except OSError:
            pass
    return detect_media_capabilities(force=True)


def _detect_image_kind(path: str) -> str:
    ext = os.path.splitext(path)[1].lower()
    if ext in (".jpg", ".jpeg"):
        return "jpg"
    if ext == ".png":
        return "png"
    if ext == "":
        try:
            with open(path, "rb") as fp:
                hdr = fp.read(4)
            if hdr[:3] == b"\xff\xd8\xff":
                return "jpg"
            if hdr == b"\x89PNG":
                return "png"
        except OSError:
            pass
    return ""


def scan_media_in_sources(sources: list[str]) -> dict:
    """Count JPEG, PNG (including extensionless), video, and audio files across input files/folders."""
    jpg_count = png_count = video_count = audio_count = 0
    jpg_bytes = png_bytes = video_bytes = audio_bytes = 0

    def _tally(path: str):
        nonlocal jpg_count, png_count, video_count, audio_count, jpg_bytes, png_bytes, video_bytes, audio_bytes
        ext = os.path.splitext(path)[1].lower()
        try:
            sz = os.path.getsize(path)
        except OSError:
            return
        img_k = _detect_image_kind(path)
        if img_k == "jpg":
            jpg_count += 1
            jpg_bytes += sz
        elif img_k == "png":
            png_count += 1
            png_bytes += sz
        elif ext in _VIDEO_EXTS:
            video_count += 1
            video_bytes += sz
        elif ext in _AUDIO_EXTS:
            audio_count += 1
            audio_bytes += sz

    for s in sources:
        if os.path.isfile(s):
            _tally(s)
        elif os.path.isdir(s):
            for dp, _, fn in os.walk(s):
                for f in fn:
                    _tally(os.path.join(dp, f))

    return {
        "jpg_count": jpg_count,
        "jpg_bytes": jpg_bytes,
        "png_count": png_count,
        "png_bytes": png_bytes,
        "video_count": video_count,
        "video_bytes": video_bytes,
        "audio_count": audio_count,
        "audio_bytes": audio_bytes,
        "has_images": (jpg_count + png_count) > 0,
        "has_videos": video_count > 0,
        "has_audio": audio_count > 0,
    }


def _probe_video_info(ffprobe: str, path: str) -> tuple[str, int]:
    """Return (codec_name, bit_rate_bps) for the primary video stream."""
    if not ffprobe:
        return "", 0
    try:
        res = subprocess.run(
            [
                ffprobe, "-v", "error", "-select_streams", "v:0",
                "-show_entries", "stream=codec_name,bit_rate", "-of", "json", path,
            ],
            capture_output=True, text=True, timeout=6, creationflags=_NO_WINDOW,
        )
        if res.returncode == 0 and res.stdout.strip():
            data = json.loads(res.stdout)
            streams = data.get("streams") or []
            if streams:
                codec = str(streams[0].get("codec_name", "")).lower()
                br = int(streams[0].get("bit_rate") or 0)
                return codec, br
    except Exception:
        pass
    return "", 0


def _convert_image(
    src: str, dst_dir: str, rel: str, image_mode: str, caps: dict,
    cancel_check: Optional[Callable[[], bool]] = None,
    native_engine: str = "auto",
) -> Optional[dict]:
    ext = os.path.splitext(src)[1].lower()
    img_kind = _detect_image_kind(src)
    orig_sz = os.path.getsize(src)

    def _try_jxl() -> Optional[dict]:
        if not (caps["jxl_available"] and img_kind in ("jpg", "png")):
            return None
        new_rel = (os.path.splitext(rel)[0] + ".jxl") if ext else (rel + ".jxl")
        out_p = os.path.join(dst_dir, new_rel)
        os.makedirs(os.path.dirname(out_p), exist_ok=True)
        cmd = [caps["cjxl"], src, out_p, "--lossless_jpeg=1", "-e", "3", "--num_threads=1"] if img_kind == "jpg" else [caps["cjxl"], src, out_p, "-d", "0", "-e", "3", "--num_threads=1"]
        rc = _run_cancellable(cmd, cancel_check)
        if rc == 0 and os.path.isfile(out_p):
            new_sz = os.path.getsize(out_p)
            if 0 < new_sz < int(orig_sz * 0.98):
                return {"orig_rel": rel.replace("\\", "/"), "new_rel": new_rel.replace("\\", "/"), "kind": "image", "codec": "jxl", "orig_kind": img_kind, "orig_ext": ext, "orig_bytes": orig_sz, "new_bytes": new_sz}
        if os.path.exists(out_p):
            os.remove(out_p)
        return None

    def _try_webp() -> Optional[dict]:
        if not (caps["webp_available"] and img_kind == "png"):
            return None
        new_rel = (os.path.splitext(rel)[0] + ".webp") if ext else (rel + ".webp")
        out_p = os.path.join(dst_dir, new_rel)
        os.makedirs(os.path.dirname(out_p), exist_ok=True)
        cmd = [caps["ffmpeg"], "-y", "-hide_banner", "-loglevel", "error", "-threads", "1", "-i", src, "-c:v", "libwebp", "-lossless", "1", "-compression_level", "6", out_p]
        rc = _run_cancellable(cmd, cancel_check)
        if rc == 0 and os.path.isfile(out_p):
            new_sz = os.path.getsize(out_p)
            if 0 < new_sz < int(orig_sz * 0.98):
                return {"orig_rel": rel.replace("\\", "/"), "new_rel": new_rel.replace("\\", "/"), "kind": "image", "codec": "webp", "orig_kind": img_kind, "orig_ext": ext, "orig_bytes": orig_sz, "new_bytes": new_sz}
        if os.path.exists(out_p):
            os.remove(out_p)
        return None

    def _try_native() -> Optional[dict]:
        if img_kind not in ("jpg", "png"):
            return None
        out_p = os.path.join(dst_dir, rel)
        os.makedirs(os.path.dirname(out_p), exist_ok=True)
        tmp_p = os.path.join(os.path.dirname(out_p), f".prism_tmp_{os.path.basename(out_p)}")
        try:
            if native_engine in ("auto", "ect") and caps.get("ect"):
                shutil.copy2(src, tmp_p)
                if _run_cancellable([caps["ect"], "-3", "-progressive", "--strict", "-quiet", tmp_p], cancel_check) != 0:
                    if os.path.exists(tmp_p):
                        os.remove(tmp_p)
            elif img_kind == "png":
                if native_engine in ("auto", "pillow") and caps.get("pillow_available"):
                    from PIL import Image
                    with Image.open(src) as im:
                        orig_rgba = im.convert("RGBA").tobytes()
                        save_kw = {"format": "PNG", "optimize": True, "compress_level": 9}
                        for k in ("icc_profile", "exif", "dpi"):
                            if k in im.info and im.info[k]:
                                save_kw[k] = im.info[k]
                        cands = [im]
                        if im.mode == "RGBA":
                            alpha = im.getchannel("A")
                            if alpha.getextrema() == (255, 255):
                                cands.append(im.convert("RGB"))
                        if im.mode in ("RGB", "RGBA"):
                            rgb = im.convert("RGB")
                            if rgb.convert("RGBA").tobytes() == orig_rgba:
                                pal = rgb.quantize(colors=256, method=Image.Quantize.FASTOCTREE, dither=Image.Dither.NONE)
                                if pal.convert("RGBA").tobytes() == orig_rgba:
                                    cands.append(pal)
                        best_sz = orig_sz
                        best_tmp = None
                        for idx, cand in enumerate(cands):
                            ctmp = f"{tmp_p}.{idx}"
                            cand.save(ctmp, **save_kw)
                            csz = os.path.getsize(ctmp)
                            if csz < best_sz:
                                best_sz = csz
                                if best_tmp and os.path.exists(best_tmp):
                                    os.remove(best_tmp)
                                best_tmp = ctmp
                            else:
                                os.remove(ctmp)
                        if best_tmp:
                            os.replace(best_tmp, tmp_p)
            elif img_kind == "jpg":
                if True:
                    # Pure-Python lossless JPEG segment trimmer (strips COM comments & trailing post-EOI bytes, keeps APPx/EXIF/ICC + exact DCT scan)
                    with open(src, "rb") as fp:
                        raw = fp.read()
                    if len(raw) >= 4 and raw[:2] == b"\xff\xd8":
                        out_buf = bytearray(b"\xff\xd8")
                        pos = 2
                        n = len(raw)
                        while pos + 1 < n:
                            if raw[pos] != 0xFF:
                                break
                            while pos < n and raw[pos] == 0xFF:
                                pos += 1
                            if pos >= n:
                                break
                            marker = raw[pos]
                            pos += 1
                            if marker == 0xD9:
                                out_buf.extend(b"\xff\xd9")
                                break
                            if marker == 0x00 or (0xD0 <= marker <= 0xD7):
                                out_buf.extend((0xFF, marker))
                                continue
                            if pos + 2 > n:
                                break
                            seg_len = (raw[pos] << 8) | raw[pos + 1]
                            if seg_len < 2 or pos + seg_len > n:
                                break
                            if marker == 0xDA:
                                out_buf.extend((0xFF, marker))
                                out_buf.extend(raw[pos:])
                                break
                            if marker != 0xFE:  # keep APP0..APP15, DQT, DHT, SOF, etc.; drop COM
                                out_buf.extend((0xFF, marker))
                                out_buf.extend(raw[pos:pos + seg_len])
                            pos += seg_len
                        if len(out_buf) < orig_sz and out_buf.endswith(b"\xff\xd9"):
                            with open(tmp_p, "wb") as fp:
                                fp.write(out_buf)

            if os.path.isfile(tmp_p):
                new_sz = os.path.getsize(tmp_p)
                if 0 < new_sz < int(orig_sz * 0.99):
                    os.replace(tmp_p, out_p)
                    return {"orig_rel": rel.replace("\\", "/"), "new_rel": rel.replace("\\", "/"), "kind": "image", "codec": "native", "orig_kind": img_kind, "orig_ext": ext, "orig_bytes": orig_sz, "new_bytes": new_sz}
                os.remove(tmp_p)
        except Exception:
            if os.path.exists(tmp_p):
                try:
                    os.remove(tmp_p)
                except OSError:
                    pass
        return None

    if image_mode == "native":
        return _try_native()
    if image_mode == "jxl":
        return _try_jxl() or _try_webp()
    if image_mode == "webp":
        return _try_webp()
    if image_mode == "hybrid":
        if img_kind == "jpg":
            return _try_jxl()
        if img_kind == "png":
            jxl_rec = _try_jxl()
            webp_rec = _try_webp()
            if jxl_rec and webp_rec:
                if webp_rec["new_bytes"] < jxl_rec["new_bytes"]:
                    jp = os.path.join(dst_dir, jxl_rec["new_rel"].replace("/", os.sep))
                    if os.path.exists(jp):
                        os.remove(jp)
                    return webp_rec
                wp = os.path.join(dst_dir, webp_rec["new_rel"].replace("/", os.sep))
                if os.path.exists(wp):
                    os.remove(wp)
                return jxl_rec
            return jxl_rec or webp_rec
    return None


def _convert_video(
    src: str, dst_dir: str, rel: str, video_mode: str, caps: dict,
    cancel_check: Optional[Callable[[], bool]] = None,
) -> Optional[dict]:
    if not caps["ffmpeg"]:
        return None
    orig_sz = os.path.getsize(src)
    ext = os.path.splitext(src)[1].lower()
    if video_mode == "native":
        out_p = os.path.join(dst_dir, rel)
        os.makedirs(os.path.dirname(out_p), exist_ok=True)
        tmp_p = os.path.join(os.path.dirname(out_p), f".prism_vtmp_{os.path.basename(out_p)}")
        cmd = [caps["ffmpeg"], "-y", "-hide_banner", "-loglevel", "error", "-i", src, "-map", "0", "-c", "copy", "-map_metadata", "0"]
        if ext in (".mp4", ".mov", ".m4v"):
            cmd += ["-movflags", "+faststart"]
        cmd.append(tmp_p)
        rc = _run_cancellable(cmd, cancel_check)
        if rc == 0 and os.path.isfile(tmp_p):
            new_sz = os.path.getsize(tmp_p)
            if 0 < new_sz < int(orig_sz * 0.99):
                os.replace(tmp_p, out_p)
                return {"orig_rel": rel.replace("\\", "/"), "new_rel": rel.replace("\\", "/"), "kind": "video", "codec": "native", "orig_ext": ext, "orig_bytes": orig_sz, "new_bytes": new_sz}
        if os.path.exists(tmp_p):
            os.remove(tmp_p)
        return None

    if video_mode == "lossless":
        lenc = caps.get("lossless_video_encoder") or ""
        if not lenc:
            return None
        new_rel = os.path.splitext(rel)[0] + ".mkv"
        out_p = os.path.join(dst_dir, new_rel)
        os.makedirs(os.path.dirname(out_p), exist_ok=True)
        if lenc == "libx265":
            vargs = ["-c:v", "libx265", "-x265-params", "lossless=1", "-preset", "fast"]
        elif lenc == "libx264":
            vargs = ["-c:v", "libx264", "-crf", "0", "-preset", "fast"]
        else:
            vargs = ["-c:v", "ffv1", "-level", "3", "-g", "1", "-slicecrc", "1"]
        cmd = [caps["ffmpeg"], "-y", "-hide_banner", "-loglevel", "error", "-i", src, *vargs, "-c:a", "copy", "-map_metadata", "0", out_p]
        rc = _run_cancellable(cmd, cancel_check)
        if rc == 0 and os.path.isfile(out_p):
            new_sz = os.path.getsize(out_p)
            if 0 < new_sz < int(orig_sz * 0.98):
                return {"orig_rel": rel.replace("\\", "/"), "new_rel": new_rel.replace("\\", "/"), "kind": "video", "codec": "lossless_mkv", "orig_ext": ext, "orig_bytes": orig_sz, "new_bytes": new_sz}
        if os.path.exists(out_p):
            os.remove(out_p)
        return None

    vcodec, src_br = _probe_video_info(caps["ffprobe"], src)
    if vcodec and vcodec not in ("h264", "avc1"):
        return None
    new_rel = os.path.splitext(rel)[0] + ".mp4"
    out_p = os.path.join(dst_dir, new_rel)
    os.makedirs(os.path.dirname(out_p), exist_ok=True)
    enc = caps["best_video_encoder"]
    if video_mode == "visual_lossless" and enc:
        if enc.startswith("av1_nvenc"):
            vargs = ["-c:v", enc, "-cq", "24", "-preset", "p5"]
        elif enc == "av1_amf":
            if src_br > 0:
                t_br = max(120_000, int(src_br * 0.65))
                m_br = max(160_000, int(src_br * 0.85))
                vargs = ["-c:v", enc, "-rc", "vbr_peak", "-b:v", str(t_br), "-maxrate", str(m_br), "-quality", "balanced"]
            else:
                vargs = ["-c:v", enc, "-rc", "cqp", "-qp_i", "24", "-qp_p", "26", "-quality", "balanced"]
        elif enc.startswith("av1_"):
            vargs = ["-c:v", enc, "-global_quality", "24"]
        elif enc == "libaom-av1":
            vargs = ["-c:v", enc, "-crf", "26", "-cpu-used", "8", "-row-mt", "1", "-tiles", "2x2"]
        elif enc == "hevc_amf":
            if src_br > 0:
                t_br = max(120_000, int(src_br * 0.65))
                m_br = max(160_000, int(src_br * 0.85))
                vargs = ["-c:v", enc, "-rc", "vbr_peak", "-b:v", str(t_br), "-maxrate", str(m_br), "-quality", "balanced"]
            else:
                vargs = ["-c:v", enc, "-rc", "cqp", "-qp_i", "22", "-qp_p", "24", "-quality", "balanced"]
        elif enc.startswith("hevc_"):
            vargs = ["-c:v", enc, "-cq", "22"]
        else:
            vargs = ["-c:v", "libx265", "-crf", "20", "-preset", "medium"]
        codec_tag = caps["best_video_codec"] or "av1"
    else:
        return None

    cmd = [caps["ffmpeg"], "-y", "-hide_banner", "-loglevel", "error", "-i", src, *vargs, "-c:a", "copy", "-map_metadata", "0", "-movflags", "+faststart", out_p]
    rc = _run_cancellable(cmd, cancel_check)
    if rc == 0 and os.path.isfile(out_p):
        new_sz = os.path.getsize(out_p)
        if 0 < new_sz < int(orig_sz * 0.90):
            return {"orig_rel": rel.replace("\\", "/"), "new_rel": new_rel.replace("\\", "/"), "kind": "video", "codec": codec_tag, "orig_ext": os.path.splitext(src)[1].lower(), "orig_bytes": orig_sz, "new_bytes": new_sz}
    if os.path.exists(out_p):
        os.remove(out_p)
    return None


def _convert_audio(
    src: str, dst_dir: str, rel: str, audio_mode: str, caps: dict,
    cancel_check: Optional[Callable[[], bool]] = None,
) -> Optional[dict]:
    if not caps["ffmpeg"] or audio_mode == "off":
        return None
    orig_sz = os.path.getsize(src)
    ext = os.path.splitext(src)[1].lower()
    if audio_mode == "lossless":
        if ext in (".wav", ".aiff", ".aif"):
            new_rel = os.path.splitext(rel)[0] + ".flac"
            out_p = os.path.join(dst_dir, new_rel)
            os.makedirs(os.path.dirname(out_p), exist_ok=True)
            cmd = [caps["ffmpeg"], "-y", "-hide_banner", "-loglevel", "error", "-threads", "1", "-i", src, "-c:a", "flac", "-compression_level", "8", "-map_metadata", "0", out_p]
            rc = _run_cancellable(cmd, cancel_check)
            if rc == 0 and os.path.isfile(out_p):
                new_sz = os.path.getsize(out_p)
                if 0 < new_sz < int(orig_sz * 0.98):
                    return {"orig_rel": rel.replace("\\", "/"), "new_rel": new_rel.replace("\\", "/"), "kind": "audio", "codec": "flac", "orig_ext": ext, "orig_bytes": orig_sz, "new_bytes": new_sz}
            if os.path.exists(out_p):
                os.remove(out_p)
            return None
        if ext == ".flac":
            audio_mode = "native"
        else:
            return None

    if audio_mode == "native":
        out_p = os.path.join(dst_dir, rel)
        os.makedirs(os.path.dirname(out_p), exist_ok=True)
        tmp_p = os.path.join(os.path.dirname(out_p), f".prism_atmp_{os.path.basename(out_p)}")
        if ext == ".flac":
            cmd = [caps["ffmpeg"], "-y", "-hide_banner", "-loglevel", "error", "-threads", "1", "-i", src, "-c:a", "flac", "-compression_level", "8", "-map_metadata", "0", tmp_p]
        else:
            cmd = [caps["ffmpeg"], "-y", "-hide_banner", "-loglevel", "error", "-threads", "1", "-i", src, "-map", "0", "-c", "copy", "-map_metadata", "0"]
            if ext == ".m4a":
                cmd += ["-movflags", "+faststart"]
            cmd.append(tmp_p)
        rc = _run_cancellable(cmd, cancel_check)
        if rc == 0 and os.path.isfile(tmp_p):
            new_sz = os.path.getsize(tmp_p)
            if 0 < new_sz < int(orig_sz * 0.99):
                os.replace(tmp_p, out_p)
                return {"orig_rel": rel.replace("\\", "/"), "new_rel": rel.replace("\\", "/"), "kind": "audio", "codec": "native", "orig_ext": ext, "orig_bytes": orig_sz, "new_bytes": new_sz}
        if os.path.exists(tmp_p):
            os.remove(tmp_p)
        return None
    return None


def _link_or_copy(sp: str, dst: str) -> None:
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    if os.path.exists(dst):
        try:
            os.remove(dst)
        except OSError:
            pass
    try:
        os.link(sp, dst)
        return
    except OSError:
        shutil.copy2(sp, dst)


def prepare_media_stage(
    sources: list[str],
    stage_dir: str,
    image_mode: str = "off",
    video_mode: str = "off",
    progress_cb: Optional[Callable[[int, str], None]] = None,
    cancel_check: Optional[Callable[[], bool]] = None,
    parallel_hw_video: bool = True,
    hw_vid_workers: int = 4,
    stats_cb: Optional[Callable[[dict], None]] = None,
    copy_non_media: bool = True,
    write_manifest: bool = True,
    audio_mode: str = "off",
    threads: int = 0,
    allow_skip_stage: bool = False,
) -> tuple[str, dict]:
    """Stage sources and transcode eligible images/videos, writing manifest if any converted."""
    caps = detect_media_capabilities()
    files_to_stage: list[tuple[str, str]] = []
    for s in sources:
        base_name = os.path.basename(os.path.abspath(s))
        if os.path.isfile(s):
            files_to_stage.append((s, base_name))
        elif os.path.isdir(s):
            root_prefix = base_name if len(sources) > 1 else ""
            for dp, _, fn in os.walk(s):
                rel_dir = os.path.relpath(dp, s)
                for f in fn:
                    sp = os.path.join(dp, f)
                    rp = os.path.join(root_prefix, rel_dir, f) if rel_dir != "." else os.path.join(root_prefix, f)
                    files_to_stage.append((sp, rp.lstrip("\\/")))

    manifest_entries: list[dict] = []
    img_jobs: list[tuple[str, str]] = []
    vid_jobs: list[tuple[str, str]] = []
    aud_jobs: list[tuple[str, str]] = []
    copy_jobs: list[tuple[str, str]] = []

    for sp, rp in files_to_stage:
        ext = os.path.splitext(sp)[1].lower()
        if image_mode != "off" and _detect_image_kind(sp) in ("jpg", "png"):
            img_jobs.append((sp, rp))
        elif video_mode != "off" and ext in _VIDEO_EXTS:
            vid_jobs.append((sp, rp))
        elif audio_mode != "off" and ext in _AUDIO_EXTS:
            aud_jobs.append((sp, rp))
        else:
            copy_jobs.append((sp, rp))

    # LPT (Largest-First) scheduling prevents single-core/single-VCN straggler tails
    if len(img_jobs) > 1:
        img_jobs.sort(key=lambda x: os.path.getsize(x[0]), reverse=True)
    if len(vid_jobs) > 1:
        vid_jobs.sort(key=lambda x: os.path.getsize(x[0]), reverse=True)
    if len(aud_jobs) > 1:
        aud_jobs.sort(key=lambda x: os.path.getsize(x[0]), reverse=True)

    def _copy_one(sp: str, rp: str) -> None:
        if cancel_check and cancel_check():
            return
        dst = os.path.join(stage_dir, rp)
        _link_or_copy(sp, dst)

    def _run_copy_batch() -> bool:
        if not copy_jobs:
            return True
        pool = ThreadPoolExecutor(max_workers=4)
        try:
            futs = [pool.submit(_copy_one, sp, rp) for sp, rp in copy_jobs]
            for fut in as_completed(futs):
                if cancel_check and cancel_check():
                    pool.shutdown(wait=False, cancel_futures=True)
                    return False
                fut.result()
            return True
        finally:
            pool.shutdown(wait=True)

    total_media = len(img_jobs) + len(vid_jobs) + len(aud_jobs)
    if (
        allow_skip_stage
        and total_media == 0
        and len(sources) == 1
        and (os.path.isdir(sources[0]) or os.path.isfile(sources[0]))
        and copy_non_media
    ):
        return sources[0], {
            "converted_count": 0,
            "skipped_count": 0,
            "orig_bytes": 0,
            "new_bytes": 0,
            "total_media_bytes": 0,
            "skipped_stage": True,
        }
    os.makedirs(stage_dir, exist_ok=True)
    total_media_bytes = (
        sum(os.path.getsize(sp) for sp, _ in img_jobs)
        + sum(os.path.getsize(sp) for sp, _ in vid_jobs)
        + sum(os.path.getsize(sp) for sp, _ in aud_jobs)
    )
    tracker = _MediaProgressTracker("Optimizing media", total_media, total_media_bytes, stats_cb=stats_cb, progress_cb=progress_cb)
    manifest_lock = threading.Lock()

    def _img_worker(sp: str, rp: str) -> tuple[Optional[dict], int]:
        orig_sz = os.path.getsize(sp)
        rec = _convert_image(sp, stage_dir, rp, image_mode, caps, cancel_check)
        if not rec and not (cancel_check and cancel_check()):
            _link_or_copy(sp, os.path.join(stage_dir, rp))
        return rec, orig_sz

    def _vid_worker(sp: str, rp: str) -> tuple[Optional[dict], int]:
        orig_sz = os.path.getsize(sp)
        rec = _convert_video(sp, stage_dir, rp, video_mode, caps, cancel_check)
        if not rec and not (cancel_check and cancel_check()):
            _link_or_copy(sp, os.path.join(stage_dir, rp))
        return rec, orig_sz

    def _aud_worker(sp: str, rp: str) -> tuple[Optional[dict], int]:
        orig_sz = os.path.getsize(sp)
        rec = _convert_audio(sp, stage_dir, rp, audio_mode, caps, cancel_check)
        if not rec and not (cancel_check and cancel_check()):
            _link_or_copy(sp, os.path.join(stage_dir, rp))
        return rec, orig_sz

    def _run_aud_batch(workers: int) -> bool:
        pool = ThreadPoolExecutor(max_workers=workers)
        try:
            futs = [pool.submit(_aud_worker, sp, rp) for sp, rp in aud_jobs]
            for fut in as_completed(futs):
                if cancel_check and cancel_check():
                    pool.shutdown(wait=False, cancel_futures=True)
                    return False
                rec, orig_sz = fut.result()
                if rec:
                    with manifest_lock:
                        manifest_entries.append(rec)
                tracker.record_file(orig_sz, rec["new_bytes"] if rec else orig_sz, converted=bool(rec), label="Optimizing audio")
            return True
        finally:
            pool.shutdown(wait=True)

    def _run_img_batch(workers: int) -> bool:
        pool = ThreadPoolExecutor(max_workers=workers)
        try:
            futs = [pool.submit(_img_worker, sp, rp) for sp, rp in img_jobs]
            for fut in as_completed(futs):
                if cancel_check and cancel_check():
                    pool.shutdown(wait=False, cancel_futures=True)
                    return False
                rec, orig_sz = fut.result()
                if rec:
                    with manifest_lock:
                        manifest_entries.append(rec)
                tracker.record_file(orig_sz, rec["new_bytes"] if rec else orig_sz, converted=bool(rec), label="Optimizing media")
            return True
        finally:
            pool.shutdown(wait=True)

    def _run_vid_batch(workers: int) -> bool:
        pool = ThreadPoolExecutor(max_workers=workers)
        try:
            futs = [pool.submit(_vid_worker, sp, rp) for sp, rp in vid_jobs]
            for fut in as_completed(futs):
                if cancel_check and cancel_check():
                    pool.shutdown(wait=False, cancel_futures=True)
                    return False
                rec, orig_sz = fut.result()
                if rec:
                    with manifest_lock:
                        manifest_entries.append(rec)
                tracker.record_file(orig_sz, rec["new_bytes"] if rec else orig_sz, converted=bool(rec), label="Optimizing video")
            return True
        finally:
            pool.shutdown(wait=True)

    tracker.start()
    try:
        procs = os.cpu_count() or 4
        default_w = max(1, procs - 2) if procs >= 4 else max(1, procs - 1)
        cpu_workers = max(1, int(threads)) if int(threads or 0) > 0 else default_w
        vid_enc = str(caps.get("video_encoder") or "")
        if caps.get("hw_accel") and video_mode == "visual_lossless":
            vid_w = 1 if "_amf" in vid_enc else max(1, min(int(hw_vid_workers or 1), 2))
        else:
            vid_w = 1
        if parallel_hw_video and (img_jobs or (copy_jobs and copy_non_media)) and vid_jobs and caps.get("hw_accel") and video_mode == "visual_lossless":
            with ThreadPoolExecutor(max_workers=3) as coord:
                f_cp = coord.submit(_run_copy_batch) if copy_non_media else None
                f_img = coord.submit(_run_img_batch, cpu_workers) if img_jobs else None
                f_vid = coord.submit(_run_vid_batch, vid_w)
                ok_cp = f_cp.result() if f_cp else True
                ok_img = f_img.result() if f_img else True
                ok_vid = f_vid.result()
                if not ok_cp or not ok_img or not ok_vid:
                    return stage_dir, {"converted_count": 0, "skipped_count": 0, "orig_bytes": 0, "new_bytes": 0, "total_media_bytes": total_media_bytes, "cancelled": True}
        else:
            if copy_non_media and not _run_copy_batch():
                return stage_dir, {"converted_count": 0, "skipped_count": 0, "orig_bytes": 0, "new_bytes": 0, "total_media_bytes": total_media_bytes, "cancelled": True}
            if img_jobs and not _run_img_batch(cpu_workers):
                return stage_dir, {"converted_count": 0, "skipped_count": 0, "orig_bytes": 0, "new_bytes": 0, "total_media_bytes": total_media_bytes, "cancelled": True}
            if aud_jobs and not _run_aud_batch(cpu_workers):
                return stage_dir, {"converted_count": 0, "skipped_count": 0, "orig_bytes": 0, "new_bytes": 0, "total_media_bytes": total_media_bytes, "cancelled": True}
            if vid_jobs and not _run_vid_batch(vid_w):
                return stage_dir, {"converted_count": 0, "skipped_count": 0, "orig_bytes": 0, "new_bytes": 0, "total_media_bytes": total_media_bytes, "cancelled": True}
    finally:
        tracker.stop()

    if manifest_entries and write_manifest:
        mpath = os.path.join(stage_dir, MANIFEST_NAME)
        with open(mpath, "w", encoding="utf-8") as mf:
            json.dump({"version": 1, "entries": manifest_entries}, mf, indent=2)

    return stage_dir, {
        "converted_count": len(manifest_entries),
        "skipped_count": tracker.skipped_count,
        "orig_bytes": sum(e["orig_bytes"] for e in manifest_entries),
        "new_bytes": sum(e["new_bytes"] for e in manifest_entries),
        "total_media_bytes": total_media_bytes,
    }


def reencode_standalone(
    sources: list[str],
    output_dir: str = "",
    image_mode: str = "hybrid",
    video_mode: str = "visual_lossless",
    output_mode: str = "folder",
    copy_non_media: bool = True,
    write_manifest: bool = True,
    stats_cb: Optional[Callable[[dict], None]] = None,
    progress_cb: Optional[Callable[[int, str], None]] = None,
    cancel_check: Optional[Callable[[], bool]] = None,
    parallel_hw_video: bool = True,
    hw_vid_workers: int = 4,
    audio_mode: str = "off",
) -> dict:
    """Re-encode images/videos/audio without creating a .prism archive (to folder or in-place)."""
    if output_mode == "folder":
        if not output_dir:
            raise ValueError("Output folder is required")
        _, st = prepare_media_stage(
            sources,
            output_dir,
            image_mode=image_mode,
            video_mode=video_mode,
            progress_cb=progress_cb,
            cancel_check=cancel_check,
            parallel_hw_video=parallel_hw_video,
            hw_vid_workers=hw_vid_workers,
            stats_cb=stats_cb,
            copy_non_media=copy_non_media,
            write_manifest=write_manifest,
            audio_mode=audio_mode,
        )
        st["output_dir"] = output_dir
        return st

    # In-place mode: convert into sibling temp folder, then replace originals when smaller
    caps = detect_media_capabilities()
    img_jobs: list[tuple[str, str, str]] = []
    vid_jobs: list[tuple[str, str, str]] = []
    aud_jobs: list[tuple[str, str, str]] = []
    for s in sources:
        ap = os.path.abspath(s)
        if os.path.isfile(ap):
            ext = os.path.splitext(ap)[1].lower()
            root_dir = os.path.dirname(ap)
            rp = os.path.basename(ap)
            if image_mode != "off" and _detect_image_kind(ap) in ("jpg", "png"):
                img_jobs.append((ap, root_dir, rp))
            elif video_mode != "off" and ext in _VIDEO_EXTS:
                vid_jobs.append((ap, root_dir, rp))
            elif audio_mode != "off" and ext in _AUDIO_EXTS:
                aud_jobs.append((ap, root_dir, rp))
        elif os.path.isdir(ap):
            for dp, _, fn in os.walk(ap):
                if ".prism_reenc_tmp" in dp:
                    continue
                for f in fn:
                    sp = os.path.join(dp, f)
                    rp = os.path.relpath(sp, ap)
                    ext = os.path.splitext(sp)[1].lower()
                    if image_mode != "off" and _detect_image_kind(sp) in ("jpg", "png"):
                        img_jobs.append((sp, ap, rp))
                    elif video_mode != "off" and ext in _VIDEO_EXTS:
                        vid_jobs.append((sp, ap, rp))
                    elif audio_mode != "off" and ext in _AUDIO_EXTS:
                        aud_jobs.append((sp, ap, rp))

    if len(img_jobs) > 1:
        img_jobs.sort(key=lambda x: os.path.getsize(x[0]), reverse=True)
    if len(vid_jobs) > 1:
        vid_jobs.sort(key=lambda x: os.path.getsize(x[0]), reverse=True)
    if len(aud_jobs) > 1:
        aud_jobs.sort(key=lambda x: os.path.getsize(x[0]), reverse=True)

    total_media = len(img_jobs) + len(vid_jobs) + len(aud_jobs)
    total_media_bytes = (
        sum(os.path.getsize(x[0]) for x in img_jobs)
        + sum(os.path.getsize(x[0]) for x in vid_jobs)
        + sum(os.path.getsize(x[0]) for x in aud_jobs)
    )
    tracker = _MediaProgressTracker("Re-encoding media", total_media, total_media_bytes, stats_cb=stats_cb, progress_cb=progress_cb)
    manifest_by_root: dict[str, list[dict]] = {}
    manifest_lock = threading.Lock()
    tmp_dirs: set[str] = set()

    def _inplace_worker(sp: str, root_dir: str, rp: str, kind: str) -> tuple[Optional[dict], int]:
        orig_sz = os.path.getsize(sp)
        if cancel_check and cancel_check():
            return None, orig_sz
        tmp_root = os.path.join(root_dir, ".prism_reenc_tmp")
        with manifest_lock:
            tmp_dirs.add(tmp_root)
        if kind == "video":
            rec = _convert_video(sp, tmp_root, rp, video_mode, caps, cancel_check)
        elif kind == "audio":
            rec = _convert_audio(sp, tmp_root, rp, audio_mode, caps, cancel_check)
        else:
            rec = _convert_image(sp, tmp_root, rp, image_mode, caps, cancel_check)
        if rec:
            conv_tmp = os.path.join(tmp_root, rec["new_rel"].replace("/", os.sep))
            final_dst = os.path.join(root_dir, rec["new_rel"].replace("/", os.sep))
            if os.path.isfile(conv_tmp):
                os.makedirs(os.path.dirname(final_dst), exist_ok=True)
                os.replace(conv_tmp, final_dst)
                if os.path.abspath(sp) != os.path.abspath(final_dst) and os.path.exists(sp):
                    os.remove(sp)
                with manifest_lock:
                    manifest_by_root.setdefault(root_dir, []).append(rec)
        return rec, orig_sz

    def _run_batch(jobs: list[tuple[str, str, str]], kind: str, workers: int, label: str) -> bool:
        pool = ThreadPoolExecutor(max_workers=workers)
        try:
            futs = [pool.submit(_inplace_worker, sp, rd, rp, kind) for sp, rd, rp in jobs]
            for fut in as_completed(futs):
                if cancel_check and cancel_check():
                    pool.shutdown(wait=False, cancel_futures=True)
                    return False
                rec, orig_sz = fut.result()
                tracker.record_file(orig_sz, rec["new_bytes"] if rec else orig_sz, converted=bool(rec), label=label)
            return True
        finally:
            pool.shutdown(wait=True)

    tracker.start()
    try:
        procs = os.cpu_count() or 4
        cpu_workers = max(1, procs - 2) if procs >= 4 else max(1, procs - 1)
        vid_enc = str(caps.get("video_encoder") or "")
        if caps.get("hw_accel") and video_mode == "visual_lossless":
            vid_w = 1 if "_amf" in vid_enc else max(1, min(int(hw_vid_workers or 1), 2))
        else:
            vid_w = 1
        if parallel_hw_video and img_jobs and vid_jobs and caps.get("hw_accel") and video_mode == "visual_lossless":
            with ThreadPoolExecutor(max_workers=2) as coord:
                f_img = coord.submit(_run_batch, img_jobs, "image", cpu_workers, "Re-encoding images")
                f_vid = coord.submit(_run_batch, vid_jobs, "video", vid_w, "Re-encoding videos")
                if not f_img.result() or not f_vid.result():
                    return {"converted_count": 0, "skipped_count": 0, "orig_bytes": 0, "new_bytes": 0, "total_media_bytes": total_media_bytes, "cancelled": True}
            if aud_jobs and not _run_batch(aud_jobs, "audio", cpu_workers, "Re-encoding audio"):
                return {"converted_count": 0, "skipped_count": 0, "orig_bytes": 0, "new_bytes": 0, "total_media_bytes": total_media_bytes, "cancelled": True}
        else:
            if img_jobs and not _run_batch(img_jobs, "image", cpu_workers, "Re-encoding images"):
                return {"converted_count": 0, "skipped_count": 0, "orig_bytes": 0, "new_bytes": 0, "total_media_bytes": total_media_bytes, "cancelled": True}
            if aud_jobs and not _run_batch(aud_jobs, "audio", cpu_workers, "Re-encoding audio"):
                return {"converted_count": 0, "skipped_count": 0, "orig_bytes": 0, "new_bytes": 0, "total_media_bytes": total_media_bytes, "cancelled": True}
            if vid_jobs and not _run_batch(vid_jobs, "video", vid_w, "Re-encoding videos"):
                return {"converted_count": 0, "skipped_count": 0, "orig_bytes": 0, "new_bytes": 0, "total_media_bytes": total_media_bytes, "cancelled": True}
    finally:
        tracker.stop()
        for td in tmp_dirs:
            shutil.rmtree(td, ignore_errors=True)

    all_entries = [e for lst in manifest_by_root.values() for e in lst]
    if write_manifest:
        for rd, entries in manifest_by_root.items():
            if entries:
                with open(os.path.join(rd, MANIFEST_NAME), "w", encoding="utf-8") as mf:
                    json.dump({"version": 1, "entries": entries}, mf, indent=2)

    return {
        "converted_count": len(all_entries),
        "skipped_count": tracker.skipped_count,
        "orig_bytes": sum(e["orig_bytes"] for e in all_entries),
        "new_bytes": sum(e["new_bytes"] for e in all_entries),
        "total_media_bytes": total_media_bytes,
        "output_dir": os.path.dirname(os.path.abspath(sources[0])) if os.path.isfile(sources[0]) else os.path.abspath(sources[0]),
    }


def _find_manifest_root(out_dir: str) -> Optional[str]:
    direct = os.path.join(out_dir, MANIFEST_NAME)
    if os.path.isfile(direct):
        return out_dir
    try:
        for entry in os.scandir(out_dir):
            if entry.is_dir(follow_symlinks=False):
                cand = os.path.join(entry.path, MANIFEST_NAME)
                if os.path.isfile(cand):
                    return entry.path
    except OSError:
        pass
    return None


def restore_extracted_media(
    out_dir: str,
    restore_images: bool = False,
    restore_videos: bool = False,
    stats_cb: Optional[Callable[[dict], None]] = None,
    cancel_check: Optional[Callable[[], bool]] = None,
    remove_manifest: bool = True,
    restore_audio: bool = False,
) -> dict:
    """Restore extracted JXL/WebP images, AV1/HEVC videos, and FLAC audio in parallel, with live stats & cancellation."""
    caps = detect_media_capabilities()
    m_root = _find_manifest_root(out_dir)

    if m_root:
        mpath = os.path.join(m_root, MANIFEST_NAME)
        with open(mpath, "r", encoding="utf-8") as mf:
            data = json.load(mf)
        entries = data.get("entries", [])
        img_entries = [e for e in entries if e.get("kind") == "image" and restore_images]
        vid_entries = [e for e in entries if e.get("kind") == "video" and restore_videos]
        aud_entries = [e for e in entries if e.get("kind") == "audio" and restore_audio and e.get("codec") == "flac"]
        jobs = img_entries + vid_entries + aud_entries
        total_bytes = sum(
            os.path.getsize(os.path.join(m_root, e["new_rel"].replace("/", os.sep)))
            for e in jobs
            if os.path.isfile(os.path.join(m_root, e["new_rel"].replace("/", os.sep)))
        )
        tracker = _MediaProgressTracker("Restoring media", len(jobs), total_bytes, stats_cb=stats_cb)
        restored = 0
        restored_lock = threading.Lock()

        def _restore_entry(e: dict) -> tuple[bool, int, int]:
            nonlocal restored
            new_p = os.path.join(m_root, e["new_rel"].replace("/", os.sep))
            orig_p = os.path.join(m_root, e["orig_rel"].replace("/", os.sep))
            if not os.path.isfile(new_p):
                return False, 0, 0
            in_sz = os.path.getsize(new_p)
            if cancel_check and cancel_check():
                return False, in_sz, in_sz
            kind = e.get("kind")
            ok = False
            if kind == "image":
                codec = e.get("codec")
                if codec == "jxl" and caps["djxl"]:
                    if e.get("orig_ext"):
                        ok = _run_cancellable([caps["djxl"], new_p, orig_p], cancel_check) == 0
                    else:
                        tmp_ext = ".jpg" if e.get("orig_kind", "jpg") == "jpg" else ".png"
                        tmp_dec = orig_p + tmp_ext
                        if _run_cancellable([caps["djxl"], new_p, tmp_dec], cancel_check) == 0 and os.path.isfile(tmp_dec):
                            os.replace(tmp_dec, orig_p)
                            ok = True
                elif codec == "webp" and caps["ffmpeg"]:
                    ok = _run_cancellable([caps["ffmpeg"], "-y", "-hide_banner", "-loglevel", "error", "-i", new_p, orig_p], cancel_check) == 0
                if ok and os.path.isfile(orig_p) and os.path.getsize(orig_p) > 0:
                    if os.path.abspath(new_p) != os.path.abspath(orig_p):
                        os.remove(new_p)
                    with restored_lock:
                        restored += 1
                    return True, in_sz, os.path.getsize(orig_p)
            elif kind == "video" and caps["ffmpeg"]:
                tmp_out = orig_p + ".tmp.mp4"
                rc = _run_cancellable(
                    [caps["ffmpeg"], "-y", "-hide_banner", "-loglevel", "error", "-i", new_p, "-c:v", "libx264", "-crf", "18", "-preset", "fast", "-c:a", "copy", "-map_metadata", "0", tmp_out],
                    cancel_check,
                )
                if rc == 0 and os.path.isfile(tmp_out) and os.path.getsize(tmp_out) > 0:
                    os.replace(tmp_out, orig_p)
                    if os.path.abspath(new_p) != os.path.abspath(orig_p) and os.path.exists(new_p):
                        os.remove(new_p)
                    with restored_lock:
                        restored += 1
                    return True, in_sz, os.path.getsize(orig_p)
                elif os.path.exists(tmp_out):
                    os.remove(tmp_out)
            elif kind == "audio" and caps["ffmpeg"] and e.get("codec") == "flac" and os.path.abspath(new_p) != os.path.abspath(orig_p):
                rc = _run_cancellable([caps["ffmpeg"], "-y", "-hide_banner", "-loglevel", "error", "-i", new_p, orig_p], cancel_check)
                if rc == 0 and os.path.isfile(orig_p) and os.path.getsize(orig_p) > 0:
                    os.remove(new_p)
                    with restored_lock:
                        restored += 1
                    return True, in_sz, os.path.getsize(orig_p)
            return False, in_sz, in_sz

        cancelled = False
        tracker.start()
        try:
            if img_entries:
                pool = ThreadPoolExecutor(max_workers=os.cpu_count() or 4)
                try:
                    futs = [pool.submit(_restore_entry, e) for e in img_entries]
                    for fut in as_completed(futs):
                        if cancel_check and cancel_check():
                            cancelled = True
                            pool.shutdown(wait=False, cancel_futures=True)
                            break
                        ok, in_sz, out_sz = fut.result()
                        tracker.record_file(in_sz, out_sz, converted=ok, label="Restoring images")
                finally:
                    pool.shutdown(wait=True)
            if not cancelled and vid_entries:
                pool = ThreadPoolExecutor(max_workers=2)
                try:
                    futs = [pool.submit(_restore_entry, e) for e in vid_entries]
                    for fut in as_completed(futs):
                        if cancel_check and cancel_check():
                            cancelled = True
                            pool.shutdown(wait=False, cancel_futures=True)
                            break
                        ok, in_sz, out_sz = fut.result()
                        tracker.record_file(in_sz, out_sz, converted=ok, label="Restoring videos")
                finally:
                    pool.shutdown(wait=True)
            if not cancelled and aud_entries:
                pool = ThreadPoolExecutor(max_workers=os.cpu_count() or 4)
                try:
                    futs = [pool.submit(_restore_entry, e) for e in aud_entries]
                    for fut in as_completed(futs):
                        if cancel_check and cancel_check():
                            cancelled = True
                            pool.shutdown(wait=False, cancel_futures=True)
                            break
                        ok, in_sz, out_sz = fut.result()
                        tracker.record_file(in_sz, out_sz, converted=ok, label="Restoring audio")
                finally:
                    pool.shutdown(wait=True)
        finally:
            tracker.stop()

        if remove_manifest and not cancelled and os.path.isfile(mpath):
            try:
                os.remove(mpath)
            except OSError:
                pass
        return {
            "restored": restored,
            "orig_bytes": total_bytes,
            "new_bytes": tracker.out_bytes,
            "cancelled": cancelled,
        }

    # Manifest-free fallback: restore .jxl and .webp files if restore_images=True
    if not restore_images:
        return {"restored": 0, "orig_bytes": 0, "new_bytes": 0, "cancelled": False}

    img_files: list[str] = []
    for dp, _, fn in os.walk(out_dir):
        for f in fn:
            ext = os.path.splitext(f)[1].lower()
            if ext in (".jxl", ".webp"):
                img_files.append(os.path.join(dp, f))
    if not img_files:
        return {"restored": 0, "orig_bytes": 0, "new_bytes": 0, "cancelled": False}

    total_bytes = sum(os.path.getsize(p) for p in img_files)
    tracker = _MediaProgressTracker("Restoring images", len(img_files), total_bytes, stats_cb=stats_cb)
    restored = 0
    restored_lock = threading.Lock()

    def _restore_raw_img(p: str) -> tuple[bool, int, int]:
        nonlocal restored
        in_sz = os.path.getsize(p)
        if cancel_check and cancel_check():
            return False, in_sz, in_sz
        stem, ext = os.path.splitext(p)
        ext_l = ext.lower()
        ok = False
        out_p = ""
        if ext_l == ".jxl" and caps["djxl"]:
            cand_jpg = stem + ".jpg"
            if _run_cancellable([caps["djxl"], p, cand_jpg], cancel_check) == 0 and os.path.isfile(cand_jpg) and os.path.getsize(cand_jpg) > 0:
                out_p = cand_jpg
                ok = True
            else:
                if os.path.exists(cand_jpg):
                    os.remove(cand_jpg)
                cand_png = stem + ".png"
                if _run_cancellable([caps["djxl"], p, cand_png], cancel_check) == 0 and os.path.isfile(cand_png) and os.path.getsize(cand_png) > 0:
                    out_p = cand_png
                    ok = True
                elif os.path.exists(cand_png):
                    os.remove(cand_png)
        elif ext_l == ".webp" and caps["ffmpeg"]:
            cand_png = stem + ".png"
            if _run_cancellable([caps["ffmpeg"], "-y", "-hide_banner", "-loglevel", "error", "-i", p, cand_png], cancel_check) == 0 and os.path.isfile(cand_png) and os.path.getsize(cand_png) > 0:
                out_p = cand_png
                ok = True
            elif os.path.exists(cand_png):
                os.remove(cand_png)
        if ok and out_p:
            if os.path.abspath(p) != os.path.abspath(out_p) and os.path.exists(p):
                os.remove(p)
            with restored_lock:
                restored += 1
            return True, in_sz, os.path.getsize(out_p)
        return False, in_sz, in_sz

    cancelled = False
    tracker.start()
    try:
        pool = ThreadPoolExecutor(max_workers=os.cpu_count() or 4)
        try:
            futs = [pool.submit(_restore_raw_img, p) for p in img_files]
            for fut in as_completed(futs):
                if cancel_check and cancel_check():
                    cancelled = True
                    pool.shutdown(wait=False, cancel_futures=True)
                    break
                ok, in_sz, out_sz = fut.result()
                tracker.record_file(in_sz, out_sz, converted=ok, label="Restoring images")
        finally:
            pool.shutdown(wait=True)
    finally:
        tracker.stop()

    return {
        "restored": restored,
        "orig_bytes": total_bytes,
        "new_bytes": tracker.out_bytes,
        "cancelled": cancelled,
    }


def restore_standalone(
    sources: list[str],
    output_dir: str = "",
    restore_images: bool = True,
    restore_videos: bool = False,
    output_mode: str = "folder",
    stats_cb: Optional[Callable[[dict], None]] = None,
    cancel_check: Optional[Callable[[], bool]] = None,
    restore_audio: bool = False,
) -> dict:
    """Restore re-encoded images/videos/audio to original formats without an archive."""
    if output_mode == "folder":
        if not output_dir:
            raise ValueError("Output folder is required")
        os.makedirs(output_dir, exist_ok=True)
        for s in sources:
            ap = os.path.abspath(s)
            if os.path.isfile(ap):
                shutil.copy2(ap, os.path.join(output_dir, os.path.basename(ap)))
            elif os.path.isdir(ap):
                dst_sub = os.path.join(output_dir, os.path.basename(ap)) if len(sources) > 1 else output_dir
                shutil.copytree(ap, dst_sub, dirs_exist_ok=True)
        res = restore_extracted_media(
            output_dir,
            restore_images=restore_images,
            restore_videos=restore_videos,
            stats_cb=stats_cb,
            cancel_check=cancel_check,
            remove_manifest=True,
            restore_audio=restore_audio,
        )
        res["output_dir"] = output_dir
        return res

    total_restored = 0
    total_orig = 0
    total_new = 0
    dirs_done: set[str] = set()
    for s in sources:
        ap = os.path.abspath(s)
        target = ap if os.path.isdir(ap) else os.path.dirname(ap)
        if target in dirs_done:
            continue
        dirs_done.add(target)
        res = restore_extracted_media(
            target,
            restore_images=restore_images,
            restore_videos=restore_videos,
            stats_cb=stats_cb,
            cancel_check=cancel_check,
            remove_manifest=True,
            restore_audio=restore_audio,
        )
        total_restored += res.get("restored", 0)
        total_orig += res.get("orig_bytes", 0)
        total_new += res.get("new_bytes", 0)
        if res.get("cancelled"):
            return {"restored": total_restored, "orig_bytes": total_orig, "new_bytes": total_new, "cancelled": True}

    first_out = os.path.dirname(os.path.abspath(sources[0])) if os.path.isfile(sources[0]) else os.path.abspath(sources[0])
    return {
        "restored": total_restored,
        "orig_bytes": total_orig,
        "new_bytes": total_new,
        "output_dir": first_out,
        "cancelled": False,
    }
