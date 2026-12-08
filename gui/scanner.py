"""PC Cold-File Storage Optimizer, Archive Recompression Prober, DiskSpaceGuard & Direct-Use Vault."""

import ctypes
import gzip
import json
import lzma
import os
import re
import shutil
import string
import subprocess
import sys
import tempfile
import threading
import time
import uuid
import zipfile
import zlib
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
from typing import Callable, Optional

import prism

VAULT_DIR = Path.home() / ".prism_vault"
VAULT_INDEX = VAULT_DIR / "index.json"
MEDIA_MANIFEST_NAME = "__prism_media_manifest__.json"

SKIP_DIRS = {
    "windows", "program files", "program files (x86)", "programdata",
    "$recycle.bin", "system volume information", "appdata", "node_modules",
    ".git", ".hg", ".svn", "__pycache__", ".venv", "venv",
    "perflogs", "recovery", "msocache", "config.msi", "$windows.~bt",
    "$windows.~ws", "windows.old", "onedrivetemp", "documents and settings",
    "all users", "default user", "default", ".cache", ".nuget", ".gradle",
    ".npm", "site-packages",
}

CONTAINER_DIRS = {
    "users", "downloads", "documents", "desktop", "pictures", "videos",
    "music", "games", "steamlibrary", "steamapps", "common", "projects",
    "code", "dev", "work", "media", "backups",
}

UNIT_FILE_EXTS = {".exe", ".sln", ".csproj", ".vcxproj", ".xcodeproj", ".app"}
UNIT_FILE_NAMES = {
    "package.json", "cargo.toml", "pyproject.toml", "setup.py", "pom.xml",
    "build.gradle", "cmakelists.txt", "makefile", "go.mod", "composer.json",
    "readme.md", "steam_appid.txt", "unityplayer.dll", "gemfile",
}
UNIT_DIR_MARKERS = {".git", ".hg", ".svn", "node_modules", ".venv", "venv"}

MEDIA_IMAGE_JPG_EXTS = {".jpg", ".jpeg"}
MEDIA_IMAGE_PNG_EXTS = {".png"}
MEDIA_VIDEO_EXTS = {".mp4", ".mov", ".mkv", ".avi", ".m4v"}
OPTIMIZABLE_MEDIA_EXTS = MEDIA_IMAGE_JPG_EXTS | MEDIA_IMAGE_PNG_EXTS | MEDIA_VIDEO_EXTS

INCOMPRESSIBLE_EXTS = {
    ".webm", ".wmv",
    ".mp3", ".aac", ".ogg", ".opus", ".flac", ".m4a",
    ".webp", ".jxl", ".gif", ".heic", ".avif",
    ".rar", ".bz2", ".zst", ".prism",
    ".cab", ".iso", ".msi", ".whl",
}

ARCHIVE_EXTS = {".7z", ".zip", ".tar", ".tgz", ".gz", ".xz", ".txz"}

STRONG_WIN_EXTS = {
    ".txt", ".log", ".json", ".xml", ".csv", ".js", ".ts", ".py", ".c", ".cpp",
    ".h", ".hpp", ".md", ".html", ".css", ".sql", ".exe", ".dll", ".wav",
    ".bmp", ".tga", ".zip", ".tar", ".gz",
}


def recycle_path(path: str) -> bool:
    """Move a file or folder to the Windows Recycle Bin (safe undoable delete)."""
    if sys.platform != "win32":
        return False
    try:
        from ctypes import wintypes

        class SHFILEOPSTRUCTW(ctypes.Structure):
            _fields_ = [
                ("hwnd", wintypes.HWND),
                ("wFunc", wintypes.UINT),
                ("pFrom", wintypes.LPCWSTR),
                ("pTo", wintypes.LPCWSTR),
                ("fFlags", ctypes.c_uint16),
                ("fAnyOperationsAborted", wintypes.BOOL),
                ("hNameMappings", ctypes.c_void_p),
                ("lpszProgressTitle", wintypes.LPCWSTR),
            ]

        FO_DELETE = 3
        FOF_ALLOWUNDO = 0x0040
        FOF_NOCONFIRMATION = 0x0010
        FOF_SILENT = 0x0004
        FOF_NOERRORUI = 0x0400
        op = SHFILEOPSTRUCTW()
        op.wFunc = FO_DELETE
        op.pFrom = os.path.abspath(path) + "\0\0"
        op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI
        res = ctypes.windll.shell32.SHFileOperationW(ctypes.byref(op))
        return res == 0 and not op.fAnyOperationsAborted
    except Exception:
        return False


def delete_permanently(path: str) -> bool:
    """Permanently delete a file or directory to immediately reclaim disk space."""
    try:
        if os.path.isdir(path):
            shutil.rmtree(path)
        elif os.path.exists(path):
            os.remove(path)
        return True
    except Exception:
        return False


class DiskSpaceGuard:
    """Pre-flight disk space checks, drive discovery, and low-storage batch planning."""

    HEADROOM_BYTES = 512 * 1024 * 1024  # 512 MB OS safety margin

    @staticmethod
    def list_drives() -> list[dict]:
        drives = []
        if sys.platform == "win32":
            for letter in string.ascii_uppercase:
                root = f"{letter}:\\"
                if os.path.exists(root):
                    try:
                        usage = shutil.disk_usage(root)
                        drives.append({
                            "drive": root,
                            "total_bytes": usage.total,
                            "free_bytes": usage.free,
                        })
                    except OSError:
                        pass
        else:
            try:
                usage = shutil.disk_usage("/")
                drives.append({"drive": "/", "total_bytes": usage.total, "free_bytes": usage.free})
            except OSError:
                pass
        return drives

    @classmethod
    def check_space(cls, target_path: str, needed_bytes: int, headroom_bytes: int = HEADROOM_BYTES) -> dict:
        probe = os.path.abspath(target_path)
        while probe and not os.path.exists(probe):
            parent = os.path.dirname(probe)
            if parent == probe:
                break
            probe = parent
        if not probe or not os.path.exists(probe):
            probe = os.path.expanduser("~")
        usage = shutil.disk_usage(probe)
        drive = os.path.splitdrive(probe)[0] + "\\" if sys.platform == "win32" else "/"
        required = max(0, int(needed_bytes)) + int(headroom_bytes)
        ok = usage.free >= required
        shortfall = max(0, required - usage.free)
        alt_drives = [d for d in cls.list_drives() if d["drive"].lower() != drive.lower() and d["free_bytes"] >= required]
        return {
            "ok": ok,
            "drive": drive,
            "free_bytes": usage.free,
            "total_bytes": usage.total,
            "needed_bytes": int(needed_bytes),
            "required_with_headroom": required,
            "shortfall_bytes": shortfall,
            "alt_drives": alt_drives,
        }

    @classmethod
    def plan_low_storage_batch(
        cls,
        items: list[dict],
        dest_dir: str,
        free_immediately: bool = False,
        simulated_free_bytes: Optional[int] = None,
    ) -> dict:
        if simulated_free_bytes is not None:
            free_bytes = int(simulated_free_bytes)
            alt_drives = []
        else:
            st = cls.check_space(dest_dir or os.path.expanduser("~"), 0, headroom_bytes=0)
            free_bytes = st["free_bytes"]
            alt_drives = st["alt_drives"]

        enriched = []
        for it in items:
            sz = int(it.get("size_bytes", 0))
            saved = int(it.get("est_saved_bytes", 0))
            est_comp = max(1024, sz - saved)
            enriched.append({**it, "_est_comp_bytes": est_comp})

        # Smallest compressed output first -> frees space fastest for larger items
        enriched.sort(key=lambda x: x["_est_comp_bytes"])

        avail = free_bytes - cls.HEADROOM_BYTES
        ordered = []
        blocked = []
        min_free_seen = avail

        for it in enriched:
            est_comp = it["_est_comp_bytes"]
            sz = int(it.get("size_bytes", 0))
            if avail < est_comp:
                blocked.append({k: v for k, v in it.items() if not k.startswith("_")})
                continue
            avail -= est_comp
            min_free_seen = min(min_free_seen, avail)
            if free_immediately:
                avail += sz
            ordered.append({k: v for k, v in it.items() if not k.startswith("_")})

        total_comp = sum(x["_est_comp_bytes"] for x in enriched)
        low_storage_mode = (free_bytes - cls.HEADROOM_BYTES) < total_comp * 1.15
        needs_immediate_delete = False
        if not free_immediately and blocked:
            # Check if immediate delete would allow fitting more/all items
            sim = cls.plan_low_storage_batch(items, dest_dir, free_immediately=True, simulated_free_bytes=free_bytes)
            if len(sim["ordered_items"]) > len(ordered):
                needs_immediate_delete = True

        return {
            "can_fit_all": len(blocked) == 0,
            "low_storage_mode": low_storage_mode,
            "needs_immediate_delete": needs_immediate_delete,
            "ordered_items": ordered,
            "blocked_items": blocked,
            "free_bytes": free_bytes,
            "alt_drives": alt_drives,
        }


def estimate_compressibility(file_path: str, size: int) -> float:
    """Multi-slice 16 KB zlib probe returning estimated savings ratio (0.0 .. 0.95)."""
    if size < 4096:
        return 0.0
    try:
        sample_len = min(16384, size)
        offsets = [int(size * p) for p in (0.20, 0.50, 0.80)] if size >= 131072 else [max(0, (size - sample_len) // 2)]
        ratios = []
        with open(file_path, "rb") as f:
            for off in offsets:
                f.seek(min(max(0, off), max(0, size - sample_len)))
                chunk = f.read(sample_len)
                if chunk:
                    comp = zlib.compress(chunk, level=1)
                    ratios.append(max(0.0, min(0.95, 1.0 - (len(comp) / len(chunk)))))
        return (sum(ratios) / len(ratios)) if ratios else 0.0
    except Exception:
        return 0.0


def _inspect_7z_manifest(file_path: str) -> Optional[dict]:
    """O(1) header inspection of a .7z archive via `7z l -slt`."""
    sz_exe = shutil.which("7z")
    if not sz_exe:
        return None
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    res = subprocess.run(
        [sz_exe, "l", "-slt", file_path],
        capture_output=True, text=True, encoding="utf-8", errors="replace", creationflags=no_win
    )
    if res.returncode != 0:
        return None
    members = []
    cur = {}
    is_solid = False
    method = ""
    for line in res.stdout.splitlines():
        s = line.strip()
        if not s:
            if "Path" in cur and int(cur.get("Size", "0") or 0) > 0 and cur.get("Folder", "-") != "+":
                members.append({
                    "path": cur["Path"],
                    "size": int(cur.get("Size", "0") or 0),
                    "packed": int(cur.get("Packed Size", "0") or 0),
                })
            cur = {}
            continue
        if " = " in s:
            k, v = s.split(" = ", 1)
            cur[k] = v
            if k == "Solid" and v == "+":
                is_solid = True
            elif k == "Method" and not method:
                method = v
    if "Path" in cur and int(cur.get("Size", "0") or 0) > 0 and cur.get("Folder", "-") != "+":
        members.append({
            "path": cur["Path"],
            "size": int(cur.get("Size", "0") or 0),
            "packed": int(cur.get("Packed Size", "0") or 0),
        })
    if not members:
        return None
    total_uncomp = sum(m["size"] for m in members)
    strong_bytes = sum(
        m["size"] for m in members
        if os.path.splitext(m["path"])[1].lower() in STRONG_WIN_EXTS
    )
    return {
        "members": members,
        "total_uncomp": total_uncomp,
        "strong_share": (strong_bytes / total_uncomp) if total_uncomp > 0 else 0.0,
        "is_solid": is_solid,
        "method": method,
    }


def _stratified_indices(n: int, k: int = 5) -> list[int]:
    if n <= k:
        return list(range(n))
    return sorted({int(round(i * (n - 1) / (k - 1))) for i in range(k)})


def _is_reparse_or_link(entry: os.DirEntry) -> bool:
    """Return True if entry is a symlink or Windows NTFS reparse point (junction)."""
    try:
        if entry.is_symlink():
            return True
        if sys.platform == "win32":
            st = entry.stat(follow_symlinks=False)
            if getattr(st, "st_file_attributes", 0) & 0x400:
                return True
    except OSError:
        return True
    return False


def _is_container_dir(path: str, is_root: bool, parent_is_users: bool) -> bool:
    """Return True for drive roots, user profile roots, and common container directories."""
    if is_root or parent_is_users or os.path.dirname(path) == path:
        return True
    return os.path.basename(path).lower() in CONTAINER_DIRS


def _is_atomic_unit(
    has_unit_marker: bool,
    direct_bytes: int,
    direct_file_count: int,
    total_bytes: int,
    child_count: int,
    substantial_children: int,
    age_spread_days: float,
) -> bool:
    """Return True if a folder is an atomic unit (game/app/project/leaf) rather than an organizing folder."""
    if has_unit_marker:
        return True
    if direct_file_count == 0 and child_count == 1:
        return False
    if substantial_children == 0:
        return True
    if substantial_children >= 2 and direct_bytes < total_bytes * 0.25:
        return False
    if substantial_children >= 2 and age_spread_days > 90.0:
        return False
    return True


def probe_archive_recompress(file_path: str, size: int, level: int = 5) -> Optional[dict]:
    """
    Stratified multi-sample head-to-head probe (up to 5 slices, <= 5 MB total):
    - .7z / .xz / .txz: compares PRISM vs LZMA2 on the exact same stratified sample (>= 8% win).
    - .zip / .gz / .tgz / .tar: compares PRISM vs actual packed bytes (>= 10% win).
    """
    if size < 65536:
        return None
    ext = os.path.splitext(file_path)[1].lower()
    if ext not in ARCHIVE_EXTS:
        return None

    MAX_SLICE = 1024 * 1024
    MAX_TOTAL = 5 * 1024 * 1024
    sample = bytearray()
    orig_comp_sample = 0
    n_slices = 0
    head_to_head_lzma2 = ext in {".7z", ".xz", ".txz"}

    try:
        if ext == ".zip":
            with zipfile.ZipFile(file_path, "r") as zf:
                infos = [zi for zi in zf.infolist() if not zi.is_dir() and zi.file_size > 0]
                tot_uncomp = sum(zi.file_size for zi in infos)
                tot_comp = sum(zi.compress_size for zi in infos)
                if tot_uncomp > 0 and (tot_comp / tot_uncomp) >= 0.96:
                    return None
                for idx in _stratified_indices(len(infos), 5):
                    if len(sample) >= MAX_TOTAL:
                        break
                    zi = infos[idx]
                    need = min(MAX_SLICE, MAX_TOTAL - len(sample))
                    with zf.open(zi, "r") as mf:
                        chunk = mf.read(need)
                    if chunk:
                        sample.extend(chunk)
                        orig_comp_sample += max(1, int(zi.compress_size * (len(chunk) / max(1, zi.file_size))))
                        n_slices += 1
        elif ext == ".7z":
            man = _inspect_7z_manifest(file_path)
            if not man:
                return None
            if man["total_uncomp"] > 0 and (size / man["total_uncomp"]) >= 0.96:
                return None
            if man["is_solid"] and "LZMA2" in man["method"].upper() and man["strong_share"] < 0.25:
                return None
            sz_exe = shutil.which("7z")
            no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
            members = man["members"]
            picks = [members[i] for i in _stratified_indices(len(members), 5)]
            with tempfile.TemporaryDirectory() as ext_tmp:
                cmd = [sz_exe, "e", "-y", f"-o{ext_tmp}", file_path, *[m["path"] for m in picks]]
                r = subprocess.run(cmd, capture_output=True, creationflags=no_win)
                if r.returncode != 0:
                    return None
                for fn in sorted(os.listdir(ext_tmp)):
                    fp = os.path.join(ext_tmp, fn)
                    if os.path.isfile(fp):
                        with open(fp, "rb") as f:
                            chunk = f.read(min(MAX_SLICE, MAX_TOTAL - len(sample)))
                        if chunk:
                            sample.extend(chunk)
                            n_slices += 1
        elif ext in {".gz", ".tgz"}:
            with open(file_path, "rb") as raw_f:
                with gzip.GzipFile(fileobj=raw_f, mode="rb") as gf:
                    sample.extend(gf.read(4 * 1024 * 1024))
                orig_comp_sample = raw_f.tell()
                n_slices = 1
        elif ext in {".xz", ".txz"}:
            with open(file_path, "rb") as raw_f:
                with lzma.open(raw_f, "rb") as xf:
                    sample.extend(xf.read(4 * 1024 * 1024))
                n_slices = 1
        elif ext == ".tar":
            with open(file_path, "rb") as f:
                sample.extend(f.read(4 * 1024 * 1024))
            orig_comp_sample = len(sample)
            n_slices = 1

        if len(sample) < 32768:
            return None

        with tempfile.TemporaryDirectory() as tmp:
            s_in = os.path.join(tmp, "sample.bin")
            s_out = os.path.join(tmp, "sample.prism")
            with open(s_in, "wb") as f:
                f.write(sample)
            prism.compress(s_in, s_out, level=level, overwrite=True)
            prism_sz = os.path.getsize(s_out)

        if head_to_head_lzma2:
            lz_comp = lzma.compress(
                bytes(sample), format=lzma.FORMAT_RAW,
                filters=[{"id": lzma.FILTER_LZMA2, "preset": level}]
            )
            orig_comp_sample = len(lz_comp)

        if orig_comp_sample <= 0:
            return None

        threshold = 0.92 if head_to_head_lzma2 else 0.90
        if prism_sz >= orig_comp_sample * threshold:
            return None

        savings_ratio = 1.0 - (prism_sz / orig_comp_sample)
        return {
            "est_savings_pct": round(savings_ratio * 100.0, 1),
            "est_saved_bytes": int(size * savings_ratio),
            "archive_type": ext.lstrip(".").upper(),
            "verified_probe": True,
            "probe_slices": n_slices,
        }
    except Exception:
        return None


def _run_prism_with_progress(
    src_path: str,
    out_arc: str,
    level: int = 5,
    orig_bytes: int = 0,
    stats_cb: Optional[Callable[[dict], None]] = None,
    cancel_check: Optional[Callable[[], bool]] = None,
    pct_offset: int = 0,
    pct_scale: float = 1.0,
    threads: int = 0,
) -> None:
    """Run `prism.exe c` with live [PROGRESS] parsing, 0.5s heartbeat, and cancellation."""
    if not stats_cb and not cancel_check:
        prism.compress(src_path, out_arc, level=level, overwrite=True, embed_meta=True, threads=threads)
        return
    exe = prism.find_prism_exe()
    cmd = [exe, "c", src_path, out_arc, "--level", str(int(level)), "-y", "--meta"]
    if int(threads or 0) > 0:
        cmd.extend(["--threads", str(int(threads))])
    no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    t0 = time.perf_counter()
    st = {
        "pct": 5, "msg": f"Compressing {os.path.basename(src_path)}...", "phase": "",
        "done_bytes": 0, "total_bytes": orig_bytes, "comp_bytes": 0,
        "has_real": False, "phase_t0": t0,
    }
    samples: list[tuple[float, int]] = []
    stop_hb = threading.Event()

    def _emit():
        if not stats_cb:
            return
        now = time.perf_counter()
        elapsed = max(0.01, now - t0)
        tot = st["total_bytes"] or orig_bytes
        proc = min(st["done_bytes"], tot) if (st["has_real"] and tot > 0) else (st["done_bytes"] if st["has_real"] else 0)
        sp = 0.0
        if len(samples) >= 2 and (now - samples[0][0]) >= 0.25 and proc >= samples[0][1]:
            sp = (proc - samples[0][1]) / (now - samples[0][0])
        if sp <= 0.0 and proc > 0:
            phase_el = max(0.01, now - st["phase_t0"])
            sp = proc / phase_el
        eta = ((tot - proc) / sp) if (sp > 0 and tot > proc) else 0.0
        disk_out = 0
        if out_arc and os.path.isfile(out_arc):
            try:
                disk_out = os.path.getsize(out_arc)
            except OSError:
                pass
        out_b = max(disk_out, int(st.get("comp_bytes") or 0))
        ratio_pct = round(max(0.01, out_b / proc * 100.0), 2) if (proc > 0 and out_b > 0) else 0.0
        stats_cb({
            "pct": min(99, max(0, pct_offset + int(st["pct"] * pct_scale))),
            "msg": st["msg"],
            "elapsed": round(elapsed, 2),
            "orig_bytes": tot,
            "processed_bytes": proc,
            "out_bytes": out_b,
            "ratio_pct": ratio_pct,
            "speed_bps": sp,
            "eta_sec": round(eta, 1),
        })

    def _hb():
        while not stop_hb.wait(0.5):
            if cancel_check and cancel_check():
                break
            _emit()

    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace", bufsize=1, creationflags=no_win)
    threading.Thread(target=_hb, daemon=True).start()
    lines = []
    try:
        for line in proc.stdout:
            if cancel_check and cancel_check():
                proc.terminate()
                proc.kill()
                raise RuntimeError("Cancelled")
            s = line.strip()
            if s.startswith("[PROGRESS]"):
                m = re.match(r"\[PROGRESS\]\s+(\d+)\s+([^\d\s]+(?:\s+[^\d\s]+)*)(?:\s+(\d+)\s+(\d+)(?:\s+(\d+))?)?$", s)
                if not m:
                    m = re.match(r"\[PROGRESS\]\s+(\d+)\s+(.*?)(?:\s+(\d+)\s+(\d+)(?:\s+(\d+))?)?$", s)
                if m:
                    new_msg = (m.group(2) or st["msg"]).strip()
                    st["pct"] = int(m.group(1))
                    st["msg"] = new_msg
                    if new_msg != st["phase"]:
                        prev_phase = st["phase"]
                        st["phase"] = new_msg
                        st["phase_t0"] = time.perf_counter()
                        samples.clear()
                        if new_msg in ("Preconditioning", "Compressing") and prev_phase in ("", "Scanning/Packing", "Packing", "Preconditioning"):
                            st["done_bytes"] = 0
                            st["has_real"] = False
                    if m.group(3) is not None and m.group(4) is not None:
                        now_s = time.perf_counter()
                        done_b = int(m.group(3))
                        tot_b = int(m.group(4))
                        if m.group(5) is not None:
                            st["comp_bytes"] = int(m.group(5))
                        st["done_bytes"] = done_b
                        if tot_b > 0:
                            st["total_bytes"] = tot_b
                        st["has_real"] = True
                        samples.append((now_s, done_b))
                        while len(samples) > 2 and (now_s - samples[0][0]) > 4.0:
                            samples.pop(0)
                    _emit()
            elif s:
                lines.append(s)
        rc = proc.wait()
        if cancel_check and cancel_check():
            raise RuntimeError("Cancelled")
        if rc != 0:
            raise RuntimeError("\n".join(lines[-5:]) or f"prism compress failed (exit {rc})")
    finally:
        stop_hb.set()


def compress_and_reclaim_item(
    src_path: str,
    level: int = 5,
    recycle_original: bool = True,
    permanent_delete: bool = False,
    spillover_dir: Optional[str] = None,
    image_mode: str = "off",
    video_mode: str = "off",
    stats_cb: Optional[Callable[[dict], None]] = None,
    cancel_check: Optional[Callable[[], bool]] = None,
    log_cb: Optional[Callable[[str], None]] = None,
) -> dict:
    """Compress a file/folder (or repack .7z) with No-Waste Gate, SHA-256 verification, and safe cleanup."""
    if not os.path.exists(src_path):
        raise FileNotFoundError(f"Source not found: {src_path}")
    src_norm = os.path.abspath(src_path).rstrip("\\/")
    is_dir = os.path.isdir(src_norm)
    is_7z = (not is_dir) and src_norm.lower().endswith(".7z")
    orig_bytes = (
        sum(f.stat().st_size for f in Path(src_norm).rglob("*") if f.is_file())
        if is_dir
        else os.path.getsize(src_norm)
    )
    arc = (src_norm[:-3] + ".prism") if is_7z else (src_norm + ".prism")
    work_arc = os.path.join(spillover_dir, os.path.basename(arc)) if spillover_dir else arc
    out_dir = os.path.dirname(work_arc) or "."
    try:
        fd, probe = tempfile.mkstemp(prefix=".prism_write_test_", dir=out_dir)
        os.close(fd)
        os.remove(probe)
    except PermissionError as exc:
        raise PermissionError(
            f'Permission denied writing to "{out_dir}". Run PRISM Studio as Administrator or move the folder to a user-writable location.'
        ) from exc
    except OSError as exc:
        raise RuntimeError(f'Cannot write to "{out_dir}": {exc}') from exc

    if is_7z:
        sz_exe = shutil.which("7z")
        if not sz_exe:
            raise RuntimeError("7z executable not found for .7z repack")
        no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
        stage = tempfile.mkdtemp(prefix="prism_7z_", dir=spillover_dir)
        try:
            subprocess.run([sz_exe, "x", "-y", f"-o{stage}", src_path], check=True, capture_output=True, creationflags=no_win)
            prism.compress(stage, work_arc, level=level, overwrite=True, embed_meta=True)
        finally:
            shutil.rmtree(stage, ignore_errors=True)
    else:
        sp = DiskSpaceGuard.check_space(work_arc, orig_bytes)
        if not sp["ok"]:
            raise RuntimeError(
                f"Insufficient disk space on {sp['drive']} (free {sp['free_bytes'] // (1024*1024)} MB)"
            )
        if image_mode != "off" or video_mode != "off":
            from gui import media_opt
            m_stage = tempfile.mkdtemp(prefix="prism_opt_media_", dir=spillover_dir)
            try:
                if log_cb:
                    log_cb(f"Optimizing media in {os.path.basename(src_path)} (images={image_mode}, videos={video_mode})...")
                def _on_m(mst: dict):
                    if stats_cb:
                        stats_cb({**mst, "pct": int(mst.get("pct", 0) * 0.45)})
                staged_src, m_stat = media_opt.prepare_media_stage([src_path], m_stage, image_mode=image_mode, video_mode=video_mode, stats_cb=_on_m if stats_cb else None, cancel_check=cancel_check, allow_skip_stage=True)
                if (cancel_check and cancel_check()) or m_stat.get("cancelled"):
                    raise RuntimeError("Cancelled")
                skipped = bool(m_stat.get("skipped_stage"))
                _run_prism_with_progress(
                    staged_src, work_arc, level=level, orig_bytes=orig_bytes, stats_cb=stats_cb,
                    cancel_check=cancel_check, pct_offset=0 if skipped else 45, pct_scale=0.95 if skipped else 0.50,
                )
            finally:
                if os.path.isdir(m_stage):
                    shutil.rmtree(m_stage, ignore_errors=True)
        else:
            _run_prism_with_progress(src_path, work_arc, level=level, orig_bytes=orig_bytes, stats_cb=stats_cb, cancel_check=cancel_check, pct_offset=0, pct_scale=0.95)

    try:
        comp_bytes = os.path.getsize(work_arc)
        if comp_bytes >= orig_bytes * 0.98:
            os.remove(work_arc)
            saved_pct = ((1.0 - comp_bytes / orig_bytes) * 100.0) if orig_bytes > 0 else 0.0
            if log_cb:
                log_cb(
                    f"Skipped {os.path.basename(src_norm)}: compressed {comp_bytes / 1048576:.1f} MB vs "
                    f"original {orig_bytes / 1048576:.1f} MB ({saved_pct:.1f}% < 2% No-Waste Gate) — original kept untouched"
                )
            return {
                "path": src_path,
                "archive": arc,
                "ok": False,
                "skipped": True,
                "orig_bytes": orig_bytes,
                "comp_bytes": comp_bytes,
                "reason": f"No meaningful space savings ({saved_pct:.1f}% < 2% No-Waste Gate)",
            }
        if stats_cb:
            stats_cb({"pct": 96, "msg": f"Verifying SHA-256 for {os.path.basename(work_arc)}...", "orig_bytes": orig_bytes, "processed_bytes": orig_bytes, "out_bytes": comp_bytes})
        vr = prism.verify_bench(work_arc, compute_sha256=True)
        if not vr.get("ok"):
            raise RuntimeError("SHA-256 verification failed")
        recycle_failed = False
        if permanent_delete:
            delete_permanently(src_norm)
            if log_cb:
                log_cb(f"Compressed & permanently deleted original: {src_norm}")
        elif recycle_original:
            recycled = recycle_path(src_norm)
            if recycled:
                if log_cb:
                    log_cb(f"Compressed & moved original to Recycle Bin: {src_norm}")
            else:
                recycle_failed = True
                if log_cb:
                    log_cb(f"Archive created & verified, but moving original to Recycle Bin failed (folder may be open/locked or exceed Recycle Bin size): {src_norm}")
        elif log_cb:
            log_cb(f"Compressed (kept original): {arc}")
        if spillover_dir and work_arc != arc:
            shutil.move(work_arc, arc)
        return {
            "path": src_path,
            "archive": arc,
            "ok": True,
            "orig_bytes": orig_bytes,
            "comp_bytes": comp_bytes,
            "recycle_failed": recycle_failed,
        }
    except Exception:
        if os.path.exists(work_arc):
            try:
                os.remove(work_arc)
            except OSError:
                pass
        raise


def compress_together_and_reclaim(
    paths: list[str],
    output_archive: str,
    level: int = 5,
    recycle_originals: bool = True,
    permanent_delete: bool = False,
    image_mode: str = "off",
    video_mode: str = "off",
    stats_cb: Optional[Callable[[dict], None]] = None,
    cancel_check: Optional[Callable[[], bool]] = None,
    log_cb: Optional[Callable[[str], None]] = None,
) -> dict:
    """Pack multiple files/folders into one solid .prism archive, verify SHA-256, and free originals."""
    valid = [os.path.abspath(p) for p in paths if os.path.exists(p)]
    if not valid:
        raise ValueError("No valid paths to compress")
    total_orig = 0
    for p in valid:
        if os.path.isdir(p):
            total_orig += sum(f.stat().st_size for f in Path(p).rglob("*") if f.is_file())
        else:
            total_orig += os.path.getsize(p)

    sp = DiskSpaceGuard.check_space(output_archive, total_orig)
    if not sp["ok"]:
        raise RuntimeError(f"Insufficient disk space on {sp['drive']}")

    stage = tempfile.mkdtemp(prefix="prism_bundle_")
    try:
        from gui import media_opt
        has_media = image_mode != "off" or video_mode != "off"
        bundle_src = stage
        skipped_stage = False
        if has_media:
            if log_cb:
                log_cb(f"Optimizing media before bundling (images={image_mode}, videos={video_mode})...")
            def _on_m(mst: dict):
                if stats_cb:
                    stats_cb({**mst, "pct": int(mst.get("pct", 0) * 0.45)})
            bundle_src, m_stat = media_opt.prepare_media_stage(valid, stage, image_mode=image_mode, video_mode=video_mode, stats_cb=_on_m if stats_cb else None, cancel_check=cancel_check, allow_skip_stage=True)
            if (cancel_check and cancel_check()) or m_stat.get("cancelled"):
                raise RuntimeError("Cancelled")
            skipped_stage = bool(m_stat.get("skipped_stage"))
        else:
            for p in valid:
                dst = os.path.join(stage, os.path.basename(p))
                if os.path.isdir(p):
                    for dp, _, fns in os.walk(p):
                        rel = os.path.relpath(dp, p)
                        tgt_dir = dst if rel == "." else os.path.join(dst, rel)
                        os.makedirs(tgt_dir, exist_ok=True)
                        for fn in fns:
                            media_opt._link_or_copy(os.path.join(dp, fn), os.path.join(tgt_dir, fn))
                else:
                    media_opt._link_or_copy(p, dst)
        use_media_scale = has_media and not skipped_stage
        _run_prism_with_progress(
            bundle_src, output_archive, level=level, orig_bytes=total_orig,
            stats_cb=stats_cb, cancel_check=cancel_check,
            pct_offset=45 if use_media_scale else 0, pct_scale=0.50 if use_media_scale else 0.95,
        )
    finally:
        if os.path.isdir(stage):
            shutil.rmtree(stage, ignore_errors=True)

    try:
        comp_bytes = os.path.getsize(output_archive)
        if comp_bytes >= total_orig * 0.98:
            os.remove(output_archive)
            return {"ok": False, "skipped": True, "reason": "No meaningful space savings (<2%)"}
        if stats_cb:
            stats_cb({"pct": 96, "msg": "Verifying SHA-256...", "orig_bytes": total_orig, "processed_bytes": total_orig, "out_bytes": comp_bytes})
        vr = prism.verify_bench(output_archive, compute_sha256=True)
        if not vr.get("ok"):
            raise RuntimeError("SHA-256 verification failed")
        for p in valid:
            if permanent_delete:
                delete_permanently(p)
            elif recycle_originals:
                recycle_path(p)
        return {
            "ok": True,
            "archive": output_archive,
            "orig_bytes": total_orig,
            "comp_bytes": comp_bytes,
            "paths": valid,
        }
    except Exception:
        if os.path.exists(output_archive):
            try:
                os.remove(output_archive)
            except OSError:
                pass
        raise


class LowStorageOrchestrator:
    """3-stage Snowball + Wave-Draining + Spillover orchestrator for low-disk-space systems."""

    @staticmethod
    def _est_workspace(item: dict) -> tuple[int, int]:
        sz = int(item.get("size_bytes", 0))
        saved = int(item.get("est_saved_bytes", 0))
        est_comp = max(1024, sz - saved)
        is_7z = str(item.get("path", "")).lower().endswith(".7z")
        workspace = (sz * 2 + est_comp) if is_7z else est_comp
        return est_comp, workspace

    @classmethod
    def plan_snowball_batch(
        cls,
        items: list[dict],
        dest_dir: str,
        free_immediately: bool = False,
        simulated_free_bytes: Optional[int] = None,
    ) -> dict:
        if simulated_free_bytes is not None:
            avail = int(simulated_free_bytes) - DiskSpaceGuard.HEADROOM_BYTES
        else:
            st = DiskSpaceGuard.check_space(dest_dir or os.path.expanduser("~"), 0, headroom_bytes=0)
            avail = st["free_bytes"] - DiskSpaceGuard.HEADROOM_BYTES

        remaining = list(items)
        ordered = []
        while remaining:
            fitting = []
            for it in remaining:
                est_comp, ws = cls._est_workspace(it)
                if ws <= avail:
                    net_yield = int(it.get("size_bytes", 0)) - est_comp
                    fitting.append((net_yield, -ws, it, est_comp))
            if not fitting:
                break
            fitting.sort(key=lambda x: (x[0], x[1]), reverse=True)
            _, _, chosen, est_comp = fitting[0]
            remaining.remove(chosen)
            ordered.append(chosen)
            avail -= est_comp
            if free_immediately:
                avail += int(chosen.get("size_bytes", 0))

        return {
            "can_fit_all": len(remaining) == 0,
            "ordered_items": ordered,
            "blocked_items": remaining,
        }

    @classmethod
    def execute_snowball_batch(
        cls,
        items: list[dict],
        level: int = 5,
        recycle_original: bool = True,
        permanent_delete: bool = False,
        image_mode: str = "off",
        video_mode: str = "off",
        progress_cb: Optional[Callable[[int, int, str], None]] = None,
        stats_cb: Optional[Callable[[dict], None]] = None,
        cancel_check: Optional[Callable[[], bool]] = None,
        log_cb: Optional[Callable[[str], None]] = None,
    ) -> dict:
        plan = cls.plan_snowball_batch(items, os.path.expanduser("~"), free_immediately=permanent_delete)
        results = []
        ordered = plan["ordered_items"]
        total = len(ordered)
        batch_orig = sum(int(x.get("size_bytes", 0)) for x in ordered)
        done_orig = 0
        out_acc = 0
        for idx, it in enumerate(ordered, 1):
            if cancel_check and cancel_check():
                results.append({"path": it["path"], "ok": False, "cancelled": True, "error": "Cancelled"})
                break
            item_sz = int(it.get("size_bytes", 0))
            if progress_cb:
                try:
                    progress_cb(idx, total, it["path"])
                except Exception:
                    pass
            def _item_stats(st: dict, _done=done_orig, _isz=item_sz, _out=out_acc, _idx=idx):
                if not stats_cb:
                    return
                proc = _done + int(st.get("processed_bytes", 0))
                tot = batch_orig or int(st.get("orig_bytes", 0))
                pct = int(proc / tot * 98) if tot > 0 else int(((_idx - 1) + st.get("pct", 0) / 100.0) / max(1, total) * 98)
                stats_cb({
                    **st,
                    "pct": min(99, max(1, pct)),
                    "orig_bytes": tot,
                    "processed_bytes": proc,
                    "out_bytes": _out + int(st.get("out_bytes", 0)),
                })
            try:
                r = compress_and_reclaim_item(
                    it["path"], level=level,
                    recycle_original=recycle_original, permanent_delete=permanent_delete,
                    image_mode=image_mode, video_mode=video_mode,
                    stats_cb=_item_stats if stats_cb else None,
                    cancel_check=cancel_check,
                    log_cb=log_cb,
                )
                results.append(r)
                done_orig += item_sz
                out_acc += int(r.get("comp_bytes", 0))
            except Exception as e:
                if log_cb:
                    log_cb(f"Failed {os.path.basename(it['path'])}: {e}")
                results.append({"path": it["path"], "ok": False, "error": str(e)})
                done_orig += item_sz
                if cancel_check and cancel_check():
                    break
        if log_cb and plan["blocked_items"]:
            for blk in plan["blocked_items"]:
                log_cb(f"Skipped (insufficient free disk space): {blk['path']}")
        return {"ok": True, "results": results, "blocked": plan["blocked_items"]}

    @staticmethod
    def wave_drain_folder(
        folder_path: str,
        output_prism: str,
        level: int = 5,
        wave_budget_bytes: int = 64 * 1024 * 1024,
    ) -> dict:
        """Compress a folder in space-bounded waves, verify each, then consolidate into one solid .prism."""
        files = []
        for dp, _, fns in os.walk(folder_path):
            for fn in sorted(fns):
                full = os.path.join(dp, fn)
                files.append((full, os.path.relpath(full, folder_path), os.path.getsize(full)))

        wave_arcs = []
        cur_wave = []
        cur_sz = 0
        for full, rel, sz in files:
            if cur_wave and cur_sz + sz > wave_budget_bytes:
                wave_arcs.append(cur_wave)
                cur_wave = []
                cur_sz = 0
            cur_wave.append((full, rel, sz))
            cur_sz += sz
        if cur_wave:
            wave_arcs.append(cur_wave)

        with tempfile.TemporaryDirectory() as tmp:
            arc_files = []
            for wi, w in enumerate(wave_arcs):
                w_dir = os.path.join(tmp, f"wave_{wi}")
                for full, rel, _ in w:
                    dst = os.path.join(w_dir, rel)
                    os.makedirs(os.path.dirname(dst), exist_ok=True)
                    shutil.copy2(full, dst)
                w_arc = os.path.join(tmp, f"wave_{wi}.prism")
                prism.compress(w_dir, w_arc, level=level, overwrite=True)
                vr = prism.verify_bench(w_arc, compute_sha256=True)
                if not vr.get("ok"):
                    raise RuntimeError(f"Wave {wi} SHA-256 verification failed")
                shutil.rmtree(w_dir, ignore_errors=True)
                arc_files.append((w_arc, w_dir))

            # Consolidate waves into one solid .prism
            consol_dir = os.path.join(tmp, "consolidated")
            os.makedirs(consol_dir, exist_ok=True)
            for w_arc, _ in arc_files:
                prism.decompress(w_arc, consol_dir, overwrite=True)
                os.remove(w_arc)
            prism.compress(consol_dir, output_prism, level=level, overwrite=True, embed_meta=True)
            vr_final = prism.verify_bench(output_prism, compute_sha256=True)
            if not vr_final.get("ok"):
                raise RuntimeError("Final consolidated SHA-256 verification failed")
        return {"ok": True, "waves": len(wave_arcs), "archive": output_prism}


class ColdFileScanner:
    def __init__(self):
        self.cancel_event = threading.Event()
        self.scanning = False

    def cancel(self):
        self.cancel_event.set()

    def scan(
        self,
        roots: list[str],
        min_age_days: int = 30,
        min_size_mb: float = 5.0,
        include_archives: bool = True,
        scan_folders: bool = True,
        progress_cb: Optional[Callable[[dict], None]] = None,
        include_media: bool = True,
    ) -> dict:
        self.cancel_event.clear()
        self.scanning = True
        t0 = time.perf_counter()
        now = time.time()
        min_size_bytes = int(min_size_mb * 1024 * 1024)
        cutoff_ts = now - (min_age_days * 86400)
        ffprobe = ""
        if include_media:
            try:
                from gui import media_opt
                ffprobe = media_opt.detect_media_capabilities().get("ffprobe", "")
            except Exception:
                pass

        lock = threading.Lock()
        last_emit = [0.0]
        counters = {
            "scanned_files": 0,
            "scanned_folders": 0,
            "scanned_bytes": 0,
            "skipped_too_new": 0,
            "skipped_too_small": 0,
            "skipped_incompressible": 0,
            "skipped_system_dirs": 0,
            "skipped_access_denied": 0,
            "skipped_already_optimized": 0,
        }

        def _emit_progress(force: bool = False, **payload):
            if not progress_cb:
                return
            now_p = time.perf_counter()
            with lock:
                if not force and (now_p - last_emit[0]) < 0.20:
                    return
                last_emit[0] = now_p
                snap = dict(counters)
            elapsed = max(0.001, now_p - t0)
            snap["files_per_sec"] = int(snap["scanned_files"] / elapsed)
            snap.update(payload)
            progress_cb(snap)

        def _merge_top_samples(a: list, b: list) -> list:
            if not b:
                return a
            merged = a + b
            if len(merged) > 20:
                merged.sort(key=lambda x: x[0], reverse=True)
                del merged[20:]
            return merged

        def _walk_meta(dirpath: str, is_root: bool = False, parent_is_users: bool = False, executor: Optional[ThreadPoolExecutor] = None):
            if os.path.isfile(os.path.join(dirpath, MEDIA_MANIFEST_NAME)):
                with lock:
                    counters["skipped_already_optimized"] += 1
                return 0, 0, 0.0, [], [], [], [], [], (0, 0, 0, 0, 0, 0), 0, []
            total_bytes = 0
            file_count = 0
            direct_bytes = 0
            direct_file_count = 0
            comp_data_bytes = 0
            has_unit_marker = False
            newest_mtime = 0.0
            top_samples: list[tuple[int, str, str]] = []
            vid_samples: list[tuple[int, str]] = []
            folder_cands: list[tuple[str, str, int, int, float, list, tuple, int, list]] = []
            file_cands: list[tuple[str, str, int, int]] = []
            arc_cands: list[tuple[str, str, int, int]] = []
            media_file_cands: list[tuple[str, str, int, int, str]] = []
            m_jpg_c = m_jpg_b = m_png_c = m_png_b = m_vid_c = m_vid_b = 0
            sm_vid_samples: list[tuple[int, str]] = []

            loc_files = 0
            loc_folders = 0
            loc_bytes = 0
            loc_small = 0
            loc_new = 0
            loc_incomp = 0
            loc_sys_dirs = 0
            loc_denied = 0
            sm_jpg_b = sm_png_b = sm_vid_b = sm_cnt = 0
            subdirs: list[tuple[str, str]] = []

            try:
                with os.scandir(dirpath) as it:
                    for entry in it:
                        if self.cancel_event.is_set():
                            break
                        if _is_reparse_or_link(entry):
                            continue
                        name = entry.name
                        try:
                            if entry.is_dir(follow_symlinks=False):
                                nl = name.lower()
                                if nl in UNIT_DIR_MARKERS or nl.endswith("_data"):
                                    has_unit_marker = True
                                if nl in SKIP_DIRS or name.startswith("."):
                                    loc_sys_dirs += 1
                                    continue
                                loc_folders += 1
                                subdirs.append((entry.path, name))
                            elif entry.is_file(follow_symlinks=False):
                                st = entry.stat(follow_symlinks=False)
                                sz = st.st_size
                                mt = st.st_mtime
                                loc_files += 1
                                loc_bytes += sz
                                file_count += 1
                                total_bytes += sz
                                direct_file_count += 1
                                direct_bytes += sz
                                if mt > newest_mtime:
                                    newest_mtime = mt
                                ext = os.path.splitext(name)[1].lower()
                                if ext in UNIT_FILE_EXTS or name.lower() in UNIT_FILE_NAMES:
                                    has_unit_marker = True
                                is_arc = ext in ARCHIVE_EXTS
                                is_media = ext in OPTIMIZABLE_MEDIA_EXTS
                                media_ext = ext
                                if not is_media and include_media and ext == "" and sz >= 4096:
                                    try:
                                        with open(entry.path, "rb") as mfp:
                                            hdr = mfp.read(4)
                                        if hdr[:3] == b"\xff\xd8\xff":
                                            is_media = True
                                            media_ext = ".jpg"
                                        elif hdr == b"\x89PNG":
                                            is_media = True
                                            media_ext = ".png"
                                    except OSError:
                                        pass
                                if is_media:
                                    if not include_media:
                                        loc_incomp += 1
                                        continue
                                    if media_ext in MEDIA_IMAGE_JPG_EXTS:
                                        m_jpg_c += 1
                                        m_jpg_b += sz
                                    elif media_ext in MEDIA_IMAGE_PNG_EXTS:
                                        m_png_c += 1
                                        m_png_b += sz
                                    else:
                                        m_vid_c += 1
                                        m_vid_b += sz
                                        vid_samples.append((sz, entry.path))
                                        if len(vid_samples) > 12:
                                            vid_samples.sort(key=lambda x: x[0], reverse=True)
                                            del vid_samples[6:]
                                    age_days = int((now - mt) / 86400)
                                    if sz >= min_size_bytes:
                                        if min_age_days == 0 or mt <= cutoff_ts:
                                            media_file_cands.append((entry.path, name, sz, age_days, media_ext))
                                    elif min_age_days == 0 or mt <= cutoff_ts:
                                        sm_cnt += 1
                                        if media_ext in MEDIA_IMAGE_JPG_EXTS:
                                            sm_jpg_b += sz
                                        elif media_ext in MEDIA_IMAGE_PNG_EXTS:
                                            sm_png_b += sz
                                        else:
                                            sm_vid_b += sz
                                            sm_vid_samples.append((sz, entry.path))
                                    continue
                                if ext in INCOMPRESSIBLE_EXTS:
                                    loc_incomp += 1
                                    continue
                                if not is_arc:
                                    comp_data_bytes += sz
                                    if sz >= 4096:
                                        top_samples.append((sz, entry.path, ext))
                                        if len(top_samples) > 40:
                                            top_samples.sort(key=lambda x: x[0], reverse=True)
                                            del top_samples[20:]
                                if sz < min_size_bytes:
                                    loc_small += 1
                                    continue
                                age_days = int((now - mt) / 86400)
                                if min_age_days > 0 and mt > cutoff_ts:
                                    loc_new += 1
                                    continue
                                if is_arc:
                                    if include_archives:
                                        arc_cands.append((entry.path, name, sz, age_days))
                                else:
                                    file_cands.append((entry.path, name, sz, age_days))
                        except OSError:
                            continue
            except OSError:
                with lock:
                    counters["skipped_access_denied"] += 1
                return 0, 0, 0.0, [], [], [], [], [], (0, 0, 0, 0, 0, 0), 0, []

            with lock:
                counters["scanned_files"] += loc_files
                counters["scanned_folders"] += loc_folders
                counters["scanned_bytes"] += loc_bytes
                counters["skipped_too_small"] += loc_small
                counters["skipped_too_new"] += loc_new
                counters["skipped_incompressible"] += loc_incomp
                counters["skipped_system_dirs"] += loc_sys_dirs

            _emit_progress(phase="walking", pct=25, found=0, current_dir=dirpath)

            this_is_users = os.path.basename(dirpath).lower() == "users"
            child_results = []
            if subdirs and not self.cancel_event.is_set():
                if executor is not None:
                    futs = []
                    for sub_p, sub_n in subdirs:
                        if self.cancel_event.is_set():
                            break
                        if sub_n.lower() == "users" or this_is_users:
                            child_results.append((sub_p, sub_n, _walk_meta(sub_p, False, this_is_users, executor)))
                        else:
                            futs.append((sub_p, sub_n, executor.submit(_walk_meta, sub_p, False, this_is_users, None)))
                    for sub_p, sub_n, fut in futs:
                        if self.cancel_event.is_set():
                            break
                        try:
                            child_results.append((sub_p, sub_n, fut.result()))
                        except Exception:
                            pass
                else:
                    for sub_p, sub_n in subdirs:
                        if self.cancel_event.is_set():
                            break
                        child_results.append((sub_p, sub_n, _walk_meta(sub_p, False, this_is_users, None)))

            for _, _, (c_bytes, c_files, c_newest, c_samples, _, _, _, _, c_mstats, c_comp_b, c_vsamp) in child_results:
                total_bytes += c_bytes
                file_count += c_files
                comp_data_bytes += c_comp_b
                if c_newest > newest_mtime:
                    newest_mtime = c_newest
                top_samples = _merge_top_samples(top_samples, c_samples)
                if c_vsamp:
                    vid_samples.extend(c_vsamp)
                    if len(vid_samples) > 12:
                        vid_samples.sort(key=lambda x: x[0], reverse=True)
                        del vid_samples[6:]
                m_jpg_c += c_mstats[0]
                m_jpg_b += c_mstats[1]
                m_png_c += c_mstats[2]
                m_png_b += c_mstats[3]
                m_vid_c += c_mstats[4]
                m_vid_b += c_mstats[5]

            sub_thresh = max(1024 * 1024, int(total_bytes * 0.08))
            sub_mtimes = []
            substantial_children = 0
            for _, _, (c_bytes, _, c_newest, _, _, _, _, _, _, _, _) in child_results:
                if c_bytes >= min_size_bytes or c_bytes >= sub_thresh:
                    substantial_children += 1
                    if c_newest > 0:
                        sub_mtimes.append(c_newest)
            age_spread_days = ((max(sub_mtimes) - min(sub_mtimes)) / 86400.0) if len(sub_mtimes) >= 2 else 0.0

            is_cont = _is_container_dir(dirpath, is_root, parent_is_users)
            passes_filter = (total_bytes >= min_size_bytes) and (min_age_days == 0 or newest_mtime <= cutoff_ts)
            should_collapse = (
                scan_folders
                and (not is_cont)
                and passes_filter
                and _is_atomic_unit(
                    has_unit_marker,
                    direct_bytes,
                    direct_file_count,
                    total_bytes,
                    len(child_results),
                    substantial_children,
                    age_spread_days,
                )
            )

            if len(top_samples) > 20:
                top_samples.sort(key=lambda x: x[0], reverse=True)
                del top_samples[20:]

            if len(vid_samples) > 6:
                vid_samples.sort(key=lambda x: x[0], reverse=True)
                del vid_samples[6:]

            mstats = (m_jpg_c, m_jpg_b, m_png_c, m_png_b, m_vid_c, m_vid_b)
            if should_collapse:
                folder_cands = [(dirpath, os.path.basename(dirpath) or dirpath, total_bytes, file_count, newest_mtime, top_samples, mstats, comp_data_bytes, vid_samples)]
                return total_bytes, file_count, newest_mtime, top_samples, folder_cands, [], [], [], mstats, comp_data_bytes, vid_samples

            sm_total = sm_jpg_b + sm_png_b + sm_vid_b
            if include_media and sm_total >= min_size_bytes and sm_cnt > 0:
                base_n = os.path.basename(dirpath) or dirpath
                loose_name = f"{base_n} (loose media)" if is_cont else base_n
                sm_stats = (sm_cnt if sm_jpg_b else 0, sm_jpg_b, sm_cnt if sm_png_b else 0, sm_png_b, sm_cnt if sm_vid_b else 0, sm_vid_b)
                folder_cands.append((dirpath, loose_name, sm_total, sm_cnt, newest_mtime, [], sm_stats, 0, sm_vid_samples[:6]))

            for _, _, (_, _, _, _, c_folders, c_fcands, c_acands, c_mcands, _, _, _) in child_results:
                folder_cands.extend(c_folders)
                file_cands.extend(c_fcands)
                arc_cands.extend(c_acands)
                media_file_cands.extend(c_mcands)

            return total_bytes, file_count, newest_mtime, top_samples, folder_cands, file_cands, arc_cands, media_file_cands, mstats, comp_data_bytes, vid_samples

        pending_folders: list[tuple[str, str, int, int, float, list, tuple, int, list]] = []
        pending_files: list[tuple[str, str, int, int]] = []
        pending_archives: list[tuple[str, str, int, int]] = []
        pending_media_files: list[tuple[str, str, int, int, str]] = []

        candidates = []
        notes = []
        archives_probed = 0
        archives_rejected = 0

        try:
            walk_workers = min(8, os.cpu_count() or 4)
            with ThreadPoolExecutor(max_workers=walk_workers) as walk_pool:
                for root in roots:
                    if self.cancel_event.is_set() or not os.path.exists(root):
                        continue
                    _, _, _, _, f_cands, fi_cands, a_cands, m_cands, _, _, _ = _walk_meta(
                        root, is_root=True, parent_is_users=False, executor=walk_pool
                    )
                    pending_folders.extend(f_cands)
                    pending_files.extend(fi_cands)
                    pending_archives.extend(a_cands)
                    pending_media_files.extend(m_cands)

            pending_folders.sort(key=lambda x: x[2], reverse=True)
            pending_files.sort(key=lambda x: x[2], reverse=True)
            pending_archives.sort(key=lambda x: x[2], reverse=True)
            pending_media_files.sort(key=lambda x: x[2], reverse=True)

            total_to_probe = len(pending_folders) + len(pending_files) + len(pending_archives) + len(pending_media_files)
            probed_count = [0]

            def _probe_folder_cand(item):
                full, name, sz, fcnt, newest_mt, samples, mstats, comp_data_bytes, vid_samples = item
                if self.cancel_event.is_set() or sz == 0:
                    return None
                mj_c, mj_b, mp_c, mp_b, mv_c, mv_b = mstats
                media_bytes = mj_b + mp_b + mv_b
                if not samples and media_bytes == 0:
                    return None
                data_ratio = 0.0
                if samples and comp_data_bytes > 0:
                    picks = [samples[i] for i in _stratified_indices(len(samples), 5)]
                    w_sum = 0.0
                    w_tot = 0
                    for s_sz, fp, _ in picks:
                        if self.cancel_event.is_set():
                            return None
                        r = estimate_compressibility(fp, s_sz)
                        w_sum += r * s_sz
                        w_tot += s_sz
                    data_ratio = (w_sum / w_tot) if w_tot > 0 else 0.0
                data_saved = int(comp_data_bytes * data_ratio)
                h264_share = 1.0
                if include_media and mv_b > 0 and vid_samples and ffprobe:
                    from gui import media_opt
                    vpicks = [vid_samples[i] for i in _stratified_indices(len(vid_samples), 3)]
                    h264_b = 0
                    tot_vb = 0
                    for vsz, vp in vpicks:
                        vcodec, _ = media_opt._probe_video_info(ffprobe, vp)
                        tot_vb += vsz
                        if not vcodec or vcodec in ("h264", "avc1"):
                            h264_b += vsz
                    if tot_vb > 0:
                        h264_share = h264_b / tot_vb
                media_saved = int(mj_b * 0.19 + mp_b * 0.21 + mv_b * 0.30 * h264_share) if include_media else 0
                est_saved = data_saved + media_saved
                ratio = (est_saved / sz) if sz > 0 else 0.0
                age_days = int((now - newest_mt) / 86400) if newest_mt > 0 else 0
                if ratio < 0.10:
                    with lock:
                        counters["skipped_incompressible"] += 1
                    return ("note", f"{name}/ ({sz / 1048576:.1f} MB): skipped — low savings ({ratio*100:.1f}%)")
                is_media_folder = media_saved >= data_saved and media_saved > 0
                return ("cand", {
                    "path": full,
                    "name": name,
                    "ext": "folder",
                    "source_kind": "media_folder" if is_media_folder else "folder",
                    "recommended_action": "reencode" if is_media_folder else "compress",
                    "is_dir": True,
                    "file_count": fcnt,
                    "media_counts": {"jpg": mj_c, "png": mp_c, "video": mv_c},
                    "media_bytes": media_bytes,
                    "verified_probe": False,
                    "size_bytes": sz,
                    "age_days": age_days,
                    "est_savings_pct": round(ratio * 100.0, 1),
                    "est_saved_bytes": est_saved,
                }, f"{name}/ ({fcnt} files, {sz / 1048576:.1f} MB): est. {ratio*100:.1f}% savings")

            def _probe_file_cand(item):
                full, fn, sz, age_days = item
                if self.cancel_event.is_set():
                    return None
                ratio = estimate_compressibility(full, sz)
                if ratio < 0.12:
                    with lock:
                        counters["skipped_incompressible"] += 1
                    return None
                ext = os.path.splitext(fn)[1].lower()
                return ("cand", {
                    "path": full,
                    "name": fn,
                    "ext": ext or "(none)",
                    "source_kind": "file",
                    "recommended_action": "compress",
                    "verified_probe": False,
                    "size_bytes": sz,
                    "age_days": age_days,
                    "est_savings_pct": round(ratio * 100.0, 1),
                    "est_saved_bytes": int(sz * ratio),
                }, None)

            def _probe_media_file_cand(item):
                full, fn, sz, age_days, ext = item
                if self.cancel_event.is_set():
                    return None
                if ext in MEDIA_VIDEO_EXTS:
                    if ffprobe:
                        from gui import media_opt
                        vcodec, _ = media_opt._probe_video_info(ffprobe, full)
                        if vcodec and vcodec not in ("h264", "avc1"):
                            with lock:
                                counters["skipped_incompressible"] += 1
                            return None
                    ratio = 0.30
                    mc = {"jpg": 0, "png": 0, "video": 1}
                elif ext in MEDIA_IMAGE_PNG_EXTS:
                    ratio = 0.21
                    mc = {"jpg": 0, "png": 1, "video": 0}
                else:
                    ratio = 0.19
                    mc = {"jpg": 1, "png": 0, "video": 0}
                return ("cand", {
                    "path": full,
                    "name": fn,
                    "ext": ext,
                    "source_kind": "media_file",
                    "recommended_action": "reencode",
                    "is_dir": False,
                    "media_counts": mc,
                    "media_bytes": sz,
                    "verified_probe": False,
                    "size_bytes": sz,
                    "age_days": age_days,
                    "est_savings_pct": round(ratio * 100.0, 1),
                    "est_saved_bytes": int(sz * ratio),
                }, None)

            def _probe_arc_cand(item):
                full, fn, sz, age_days = item
                if self.cancel_event.is_set():
                    return None
                probe = probe_archive_recompress(full, sz)
                if not probe:
                    return ("arc_rej", f"{fn} ({sz / 1048576:.1f} MB): probed — skipped (PRISM did not beat existing archive by >= 8-10%)")
                ext = os.path.splitext(fn)[1].lower()
                return ("arc_cand", {
                    "path": full,
                    "name": fn,
                    "ext": ext,
                    "source_kind": "archive",
                    "recommended_action": "compress",
                    "verified_probe": True,
                    "size_bytes": sz,
                    "age_days": age_days,
                    "est_savings_pct": probe["est_savings_pct"],
                    "est_saved_bytes": probe["est_saved_bytes"],
                }, f"{fn}: verified +{probe['est_savings_pct']}% savings ({probe['probe_slices']} slices)")

            if total_to_probe > 0 and not self.cancel_event.is_set():
                with ThreadPoolExecutor(max_workers=walk_workers) as probe_pool:
                    futs = [probe_pool.submit(_probe_folder_cand, it) for it in pending_folders]
                    futs.extend(probe_pool.submit(_probe_file_cand, it) for it in pending_files)
                    futs.extend(probe_pool.submit(_probe_media_file_cand, it) for it in pending_media_files)
                    for fut in as_completed(futs):
                        probed_count[0] += 1
                        res = fut.result()
                        if res:
                            kind = res[0]
                            if kind == "note":
                                notes.append(res[1])
                            elif kind == "cand":
                                candidates.append(res[1])
                                if res[2]:
                                    notes.append(res[2])
                        pct = 50 + int(48 * probed_count[0] / max(1, total_to_probe))
                        _emit_progress(phase="probing", pct=pct, probed=probed_count[0], total_to_probe=total_to_probe, found=len(candidates))

                if pending_archives and not self.cancel_event.is_set():
                    arc_workers = min(4, os.cpu_count() or 4)
                    with ThreadPoolExecutor(max_workers=arc_workers) as arc_pool:
                        futs = [arc_pool.submit(_probe_arc_cand, it) for it in pending_archives]
                        for fut in as_completed(futs):
                            probed_count[0] += 1
                            archives_probed += 1
                            res = fut.result()
                            if res:
                                if res[0] == "arc_rej":
                                    archives_rejected += 1
                                    notes.append(res[1])
                                elif res[0] == "arc_cand":
                                    candidates.append(res[1])
                                    notes.append(res[2])
                            pct = 50 + int(48 * probed_count[0] / max(1, total_to_probe))
                            _emit_progress(phase="probing", pct=pct, probed=probed_count[0], total_to_probe=total_to_probe, found=len(candidates))
        finally:
            self.scanning = False

        candidates.sort(key=lambda x: x["est_saved_bytes"], reverse=True)
        total_est_saved = sum(c["est_saved_bytes"] for c in candidates)
        media_est_saved = sum(c["est_saved_bytes"] for c in candidates if c.get("recommended_action") == "reencode")
        compress_est_saved = sum(c["est_saved_bytes"] for c in candidates if c.get("recommended_action") != "reencode")
        return {
            "cancelled": self.cancel_event.is_set(),
            "elapsed_sec": round(time.perf_counter() - t0, 2),
            "scanned_folders": counters["scanned_folders"],
            "scanned_files": counters["scanned_files"],
            "scanned_bytes": counters["scanned_bytes"],
            "skipped_too_new": counters["skipped_too_new"],
            "skipped_too_small": counters["skipped_too_small"],
            "skipped_incompressible": counters["skipped_incompressible"],
            "skipped_system_dirs": counters["skipped_system_dirs"],
            "skipped_access_denied": counters["skipped_access_denied"],
            "skipped_already_optimized": counters["skipped_already_optimized"],
            "archives_probed": archives_probed,
            "archives_rejected": archives_rejected,
            "notes": notes[:50],
            "candidates": candidates[:500],
            "total_candidates": len(candidates),
            "total_est_saved_bytes": total_est_saved,
            "media_est_saved_bytes": media_est_saved,
            "compress_est_saved_bytes": compress_est_saved,
        }


class DirectUseVault:
    """Manages permanently compressed archives with instant direct-open support."""

    def __init__(self, vault_dir: Path = VAULT_DIR):
        self.vault_dir = Path(vault_dir)
        self.index_file = self.vault_dir / "index.json"
        self.cache_dir = Path(tempfile.gettempdir()) / "prism_studio_vault_cache"

    def _load_index(self) -> list[dict]:
        if self.index_file.exists():
            try:
                with open(self.index_file, "r", encoding="utf-8") as f:
                    return json.load(f)
            except Exception:
                return []
        return []

    def _save_index(self, items: list[dict]) -> None:
        self.vault_dir.mkdir(parents=True, exist_ok=True)
        with open(self.index_file, "w", encoding="utf-8") as f:
            json.dump(items, f, indent=2)

    def list_items(self) -> list[dict]:
        items = self._load_index()
        valid = [it for it in items if os.path.exists(it.get("archive_path", ""))]
        if len(valid) != len(items):
            self._save_index(valid)
        return valid

    def add_item(
        self,
        src_path: str,
        level: int = 5,
        recycle_original: bool = False,
        permanent_delete: bool = False,
    ) -> dict:
        if not os.path.exists(src_path):
            raise FileNotFoundError(f"Source not found: {src_path}")
        self.vault_dir.mkdir(parents=True, exist_ok=True)
        item_id = uuid.uuid4().hex[:12]
        name = os.path.basename(os.path.abspath(src_path))
        arc_path = str(self.vault_dir / f"{item_id}_{name}.prism")
        is_dir = os.path.isdir(src_path)

        orig_bytes = (
            sum(f.stat().st_size for f in Path(src_path).rglob("*") if f.is_file())
            if is_dir
            else os.path.getsize(src_path)
        )

        sp = DiskSpaceGuard.check_space(arc_path, orig_bytes)
        if not sp["ok"]:
            raise RuntimeError(f"Insufficient disk space on {sp['drive']}")

        try:
            prism.compress(src_path, arc_path, level=level, overwrite=True, embed_meta=True)
            v_res = prism.verify_bench(arc_path, compute_sha256=True)
            if not v_res.get("ok"):
                raise RuntimeError("SHA-256 verification failed after vault compression")
        except Exception:
            if os.path.exists(arc_path):
                os.remove(arc_path)
            raise

        comp_bytes = os.path.getsize(arc_path)
        recycled = False
        if permanent_delete:
            recycled = delete_permanently(src_path)
        elif recycle_original:
            recycled = recycle_path(src_path)

        entry = {
            "id": item_id,
            "name": name,
            "original_path": os.path.abspath(src_path),
            "archive_path": arc_path,
            "is_dir": is_dir,
            "orig_bytes": orig_bytes,
            "comp_bytes": comp_bytes,
            "saved_bytes": max(0, orig_bytes - comp_bytes),
            "added_at": time.strftime("%Y-%m-%d %H:%M:%S"),
            "recycled_original": recycled,
        }
        items = self._load_index()
        items.insert(0, entry)
        self._save_index(items)
        return entry

    def open_item(self, item_id: str, launch: bool = True) -> dict:
        items = self._load_index()
        item = next((x for x in items if x["id"] == item_id), None)
        if not item:
            raise KeyError(f"Vault item not found: {item_id}")
        arc = item["archive_path"]
        target_dir = self.cache_dir / item_id
        target_dir.mkdir(parents=True, exist_ok=True)

        if item.get("is_dir"):
            prism.decompress(arc, str(target_dir), overwrite=True)
            open_target = str(target_dir)
        else:
            out_file = str(target_dir / item["name"])
            prism.decompress(arc, out_file, overwrite=True)
            open_target = out_file

        if launch and sys.platform == "win32":
            os.startfile(open_target)
        return {"ok": True, "opened_path": open_target}

    def restore_item(self, item_id: str, dest_path: Optional[str] = None, overwrite: bool = False) -> dict:
        items = self._load_index()
        item = next((x for x in items if x["id"] == item_id), None)
        if not item:
            raise KeyError(f"Vault item not found: {item_id}")
        dst = dest_path or item["original_path"]
        prism.decompress(item["archive_path"], dst, overwrite=overwrite)
        return {"ok": True, "restored_path": dst}

    def remove_item(self, item_id: str, delete_archive: bool = True) -> dict:
        items = self._load_index()
        kept = []
        removed = None
        for x in items:
            if x["id"] == item_id:
                removed = x
            else:
                kept.append(x)
        if removed and delete_archive and os.path.exists(removed["archive_path"]):
            os.remove(removed["archive_path"])
        self._save_index(kept)
        return {"ok": True}
