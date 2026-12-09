"""PRISM Studio Backend API — Async TaskManager, Explorer, Overwrite, Direct-Open, Vault & Benchmarks."""

import base64
import hashlib
import http.server
import json
import lzma
import mimetypes
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import uuid
from pathlib import Path
from typing import Optional

import prism
from gui import repacker
from gui.folder_sizer import FolderSizer
from gui.scanner import (
    ColdFileScanner,
    DirectUseVault,
    DiskSpaceGuard,
    LowStorageOrchestrator,
    compress_together_and_reclaim,
)
from gui import media_opt
from gui import win_integration

_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
_NORMAL_PRIORITY = 0x00000020 if os.name == "nt" else 0


def _disable_win_ecoqos() -> bool:
    """Disable Windows 11 EcoQoS background throttling and keep process at Normal priority."""
    if os.name != "nt":
        return False
    try:
        import ctypes
        from ctypes import wintypes

        class _PowerThrottlingState(ctypes.Structure):
            _fields_ = [
                ("Version", wintypes.ULONG),
                ("ControlMask", wintypes.ULONG),
                ("StateMask", wintypes.ULONG),
            ]

        k32 = ctypes.windll.kernel32
        k32.GetCurrentProcess.restype = wintypes.HANDLE
        k32.SetPriorityClass.argtypes = [wintypes.HANDLE, wintypes.DWORD]
        k32.SetProcessInformation.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
        hproc = k32.GetCurrentProcess()
        k32.SetPriorityClass(hproc, _NORMAL_PRIORITY)
        pts = _PowerThrottlingState(1, 0x1 | 0x4, 0)
        k32.SetProcessInformation(hproc, 4, ctypes.byref(pts), ctypes.sizeof(pts))
        return True
    except Exception:
        return False


def detect_cpu_info() -> dict:
    """Return {'physical_cores': int, 'logical_threads': int} for the host CPU."""
    logical = max(1, os.cpu_count() or 1)
    physical = 0
    if sys.platform == "win32":
        try:
            import ctypes
            from ctypes import wintypes

            class _SYSTEM_LOGICAL_PROCESSOR_INFORMATION(ctypes.Structure):
                _fields_ = [
                    ("ProcessorMask", ctypes.c_size_t),
                    ("Relationship", ctypes.c_int),
                    ("Reserved", ctypes.c_ulonglong * 2),
                ]

            k32 = ctypes.windll.kernel32
            buf_len = wintypes.DWORD(0)
            k32.GetLogicalProcessorInformation(None, ctypes.byref(buf_len))
            if buf_len.value > 0:
                entry_sz = ctypes.sizeof(_SYSTEM_LOGICAL_PROCESSOR_INFORMATION)
                count = buf_len.value // entry_sz
                arr = (_SYSTEM_LOGICAL_PROCESSOR_INFORMATION * count)()
                if k32.GetLogicalProcessorInformation(arr, ctypes.byref(buf_len)):
                    cores = sum(1 for item in arr if item.Relationship == 0)
                    if 1 <= cores <= logical:
                        physical = cores
        except Exception:
            physical = 0
    if physical <= 0:
        try:
            import psutil  # type: ignore
            c = psutil.cpu_count(logical=False)
            if c and 1 <= int(c) <= logical:
                physical = int(c)
        except Exception:
            physical = 0
    if physical <= 0:
        physical = max(1, logical // 2) if logical >= 2 else 1
    return {"physical_cores": physical, "logical_threads": logical}


def default_cpu_threads(logical: int) -> int:
    """Leave 2 threads free on >= 4-thread CPUs (1 on smaller CPUs) for host responsiveness."""
    l = max(1, int(logical or 1))
    return max(1, l - 2) if l >= 4 else max(1, l - 1)


_DEFAULT_SETTINGS = {
    "theme": "dark",
    "size_unit": "MB (1024)",
    "default_level": 9,
    "default_threads": 0,
    "default_output_dir": "",
    "enable_ptns": True,
    "overwrite_policy": "ask",  # ask | overwrite | skip
    "embed_meta": True,
    "auto_verify": True,
    "show_stats_drawer": False,
    "folder_size_mode": "auto",  # auto | everything | native | off
    "everything_path": "",
    "media_prompt_on_compress": True,
    "media_image_mode": "native",  # off | jxl | webp | hybrid | native
    "media_video_mode": "native",  # off | native | lossless | visual_lossless
    "media_audio_mode": "native",  # off | native | lossless
    "extract_restore_images": "restore",  # restore | modern
    "extract_restore_videos": "modern",  # modern | restore
    "extract_restore_audio": "restore",  # restore | modern
    "recent_archives": [],
}


class _LocalMediaServer:
    """Lazy localhost-only HTTP Range server for smooth <video> playback in WebView2."""

    def __init__(self):
        self._lock = threading.Lock()
        self._tokens: dict[str, str] = {}
        self._server: Optional[http.server.ThreadingHTTPServer] = None
        self._port: int = 0

    def _ensure_started(self) -> int:
        with self._lock:
            if self._server is not None:
                return self._port
            tokens = self._tokens
            lock = self._lock

            class _Handler(http.server.BaseHTTPRequestHandler):
                def log_message(self, format, *args):
                    pass

                def do_GET(self):
                    if not self.path.startswith("/media/"):
                        self.send_error(404)
                        return
                    tok = self.path[len("/media/"):].split("?", 1)[0]
                    with lock:
                        fpath = tokens.get(tok)
                    if not fpath or not os.path.isfile(fpath):
                        self.send_error(404)
                        return
                    size = os.path.getsize(fpath)
                    ctype = mimetypes.guess_type(fpath)[0] or "application/octet-stream"
                    rng = self.headers.get("Range")
                    start, end = 0, size - 1
                    status = 200
                    if rng and rng.startswith("bytes="):
                        parts = rng[6:].split("-", 1)
                        try:
                            if parts[0]:
                                start = max(0, int(parts[0]))
                            if len(parts) > 1 and parts[1]:
                                end = min(size - 1, int(parts[1]))
                            if start <= end < size:
                                status = 206
                            else:
                                self.send_response(416)
                                self.send_header("Content-Range", f"bytes */{size}")
                                self.end_headers()
                                return
                        except ValueError:
                            start, end = 0, size - 1
                    length = max(0, end - start + 1)
                    self.send_response(status)
                    self.send_header("Content-Type", ctype)
                    self.send_header("Accept-Ranges", "bytes")
                    self.send_header("Content-Length", str(length))
                    if status == 206:
                        self.send_header("Content-Range", f"bytes {start}-{end}/{size}")
                    self.end_headers()
                    try:
                        with open(fpath, "rb") as fp:
                            fp.seek(start)
                            rem = length
                            while rem > 0:
                                chunk = fp.read(min(65536, rem))
                                if not chunk:
                                    break
                                self.wfile.write(chunk)
                                rem -= len(chunk)
                    except OSError:
                        pass

            srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), _Handler)
            srv.daemon_threads = True
            self._port = srv.server_address[1]
            self._server = srv
            threading.Thread(target=srv.serve_forever, daemon=True).start()
            return self._port

    def register(self, path: str) -> str:
        port = self._ensure_started()
        ap = os.path.abspath(path)
        tok = hashlib.sha1(ap.encode("utf-8")).hexdigest()[:16]
        with self._lock:
            self._tokens[tok] = ap
        return f"http://127.0.0.1:{port}/media/{tok}"

    def stop(self) -> None:
        with self._lock:
            if self._server is not None:
                try:
                    self._server.shutdown()
                    self._server.server_close()
                except Exception:
                    pass
                self._server = None


class PrismStudioAPI:
    def __init__(
        self,
        vault_dir: Optional[Path] = None,
        settings_file: Optional[Path] = None,
        initial_open_path: Optional[str] = None,
        initial_pack_path: Optional[str] = None,
    ):
        _disable_win_ecoqos()
        self._window = None
        self._settings_file = Path(settings_file) if settings_file else (Path.home() / ".prism_studio.json")
        self._custom_bench_file = Path.home() / ".prism_custom_benchmarks.json"
        self._cpu_info = detect_cpu_info()
        self._initial_open_path = initial_open_path
        self._initial_pack_path = initial_pack_path
        self._settings = self._load_settings()
        self._loaded_archive: Optional[str] = None
        self._archive_meta: dict = {}
        self._archive_entries: list[dict] = []
        self._running_proc: Optional[subprocess.Popen] = None
        self._cancel_requested = False
        self._is_busy = False
        self._scanner = ColdFileScanner()
        self._folder_sizer = FolderSizer()
        self._vault = DirectUseVault(vault_dir=vault_dir) if vault_dir else DirectUseVault()
        self._temp_view_dir = Path(tempfile.gettempdir()) / f"prism_studio_view_{uuid.uuid4().hex[:8]}"
        self._temp_view_dir.mkdir(parents=True, exist_ok=True)
        self._media_server = _LocalMediaServer()
        self._emit_lock = threading.Lock()
        self._emit_cv = threading.Condition(self._emit_lock)
        self._emit_queue: list[tuple[str, dict]] = []
        self._emit_latest_progress: Optional[tuple[str, dict]] = None
        self._emit_stop = False
        self._emit_thread = threading.Thread(target=self._emit_loop, daemon=True)
        self._emit_thread.start()

    def _attach_window(self, window):
        self._window = window

    def _cleanup(self):
        with self._emit_lock:
            self._emit_stop = True
            self._emit_cv.notify_all()
        self._folder_sizer.cancel_active()
        if self._running_proc:
            try:
                self._running_proc.terminate()
            except Exception:
                pass
        self._media_server.stop()
        shutil.rmtree(self._temp_view_dir, ignore_errors=True)

    def _emit_loop(self):
        while True:
            batch: list[tuple[str, dict]] = []
            prog: Optional[tuple[str, dict]] = None
            with self._emit_lock:
                while not self._emit_stop and not self._emit_queue and self._emit_latest_progress is None:
                    self._emit_cv.wait(timeout=0.5)
                if self._emit_stop:
                    break
                if self._emit_queue:
                    batch = self._emit_queue
                    self._emit_queue = []
                if self._emit_latest_progress is not None:
                    prog = self._emit_latest_progress
                    self._emit_latest_progress = None
            win = self._window
            if win is None:
                continue
            has_done = any(ev == "task_done" for ev, _ in batch)
            for ev, pl in batch:
                try:
                    data_json = json.dumps(pl)
                    win.evaluate_js(f"window.__prismEvent && window.__prismEvent({json.dumps(ev)}, {data_json});")
                except Exception:
                    pass
            if prog is not None and not has_done:
                ev, pl = prog
                try:
                    data_json = json.dumps(pl)
                    win.evaluate_js(f"window.__prismEvent && window.__prismEvent({json.dumps(ev)}, {data_json});")
                except Exception:
                    pass

    def _emit(self, event: str, payload: dict):
        if self._window is None:
            return
        with self._emit_lock:
            if event == "task_progress":
                self._emit_latest_progress = (event, payload)
            else:
                if event == "task_done":
                    self._emit_latest_progress = None
                if len(self._emit_queue) >= 200:
                    self._emit_queue.pop(0)
                self._emit_queue.append((event, payload))
            self._emit_cv.notify()

    def _load_settings(self) -> dict:
        defaults = dict(_DEFAULT_SETTINGS)
        if self._settings_file.exists():
            try:
                with open(self._settings_file, "r", encoding="utf-8") as f:
                    defaults.update(json.load(f))
            except Exception:
                pass
        return defaults

    def get_startup_action(self) -> dict:
        if self._initial_open_path:
            p = self._initial_open_path
            self._initial_open_path = None
            return {"action": "open", "path": p}
        if self._initial_pack_path:
            p = self._initial_pack_path
            self._initial_pack_path = None
            return {"action": "pack", "path": p}
        return {"action": None}

    def get_settings(self) -> dict:
        s = dict(self._settings)
        max_t = self._cpu_info["logical_threads"]
        try:
            dt = int(s.get("default_threads", 0) or 0)
        except (TypeError, ValueError):
            dt = 0
        s["default_threads"] = 0 if dt <= 0 else min(dt, max_t)
        s["cpu_info"] = dict(self._cpu_info)
        s["prism_associated"] = win_integration.is_prism_associated()
        s["shell_registered"] = win_integration.is_registered()
        s["everything_status"] = self._folder_sizer.get_everything_status(s.get("everything_path", ""))
        s["media_capabilities"] = media_opt.detect_media_capabilities()
        return s

    def save_settings(self, updates: dict) -> dict:
        clean = dict(updates or {})
        if "default_threads" in clean:
            try:
                dt = int(clean["default_threads"] or 0)
            except (TypeError, ValueError):
                dt = 0
            clean["default_threads"] = 0 if dt <= 0 else min(dt, self._cpu_info["logical_threads"])
        self._settings.update(clean)
        self._settings["recent_archives"] = self._settings.get("recent_archives", [])[:10]
        with open(self._settings_file, "w", encoding="utf-8") as f:
            json.dump(self._settings, f, indent=2)
        return self.get_settings()

    def reset_settings(self) -> dict:
        recent = self._settings.get("recent_archives", [])
        self._settings = dict(_DEFAULT_SETTINGS)
        self._settings["recent_archives"] = recent[:10]
        with open(self._settings_file, "w", encoding="utf-8") as f:
            json.dump(self._settings, f, indent=2)
        return self.get_settings()

    def install_native_media_tool(self, tool_id: str) -> dict:
        try:
            caps = media_opt.install_native_tool(tool_id)
            return {"ok": True, "media_capabilities": caps}
        except Exception as exc:
            return {"ok": False, "error": str(exc)}

    def uninstall_native_media_tool(self, tool_id: str) -> dict:
        try:
            caps = media_opt.uninstall_native_tool(tool_id)
            return {"ok": True, "media_capabilities": caps}
        except Exception as exc:
            return {"ok": False, "error": str(exc)}

    def set_prism_association(self, enabled: bool) -> dict:
        return (
            win_integration.register_prism_association()
            if enabled
            else win_integration.unregister_prism_association()
        )

    def register_shell(self) -> dict:
        return win_integration.register_shell_integration()

    def unregister_shell(self) -> dict:
        return win_integration.unregister_shell_integration()

    # ==================== DIALOGS ====================
    def pick_files(self, multiple: bool = True, filter_prism: bool = False) -> list[str]:
        if not self._window:
            return []
        import webview
        ft = ("PRISM Archives (*.prism)",) if filter_prism else ("All Files (*.*)",)
        res = self._window.create_file_dialog(
            webview.FileDialog.OPEN, allow_multiple=multiple, file_types=ft
        )
        return list(res) if res else []

    def pick_folder(self) -> str:
        if not self._window:
            return ""
        import webview
        res = self._window.create_file_dialog(webview.FileDialog.FOLDER)
        return res[0] if res else ""

    def pick_save_archive(self, default_name: str = "archive.prism") -> str:
        if not self._window:
            return ""
        import webview
        res = self._window.create_file_dialog(
            webview.FileDialog.SAVE, save_filename=default_name, file_types=("PRISM Archives (*.prism)",)
        )
        return res if isinstance(res, str) else (res[0] if res else "")

    # ==================== OVERWRITE CHECK ====================
    def check_conflicts(self, target_paths: list[str]) -> dict:
        conflicts = [p for p in target_paths if os.path.isfile(p)]
        return {"has_conflicts": len(conflicts) > 0, "conflicts": conflicts[:50], "total_conflicts": len(conflicts)}

    @staticmethod
    def _resolve_extract_dir(
        archive_path: str,
        out_dir: str,
        create_subfolder: bool = False,
        entries: Optional[list[str]] = None,
    ) -> str:
        base = os.path.abspath(out_dir)
        if entries and len(entries) == 1 and entries[0].endswith("/"):
            return base
        if create_subfolder:
            stem = Path(archive_path).stem or "extracted"
            return os.path.join(base, stem)
        return base

    @staticmethod
    def _resolve_strip_prefix(entries: Optional[list[str]], create_subfolder: bool) -> str:
        if not entries or len(entries) != 1 or not entries[0].endswith("/"):
            return ""
        single_dir = entries[0]
        if create_subfolder:
            trimmed = single_dir.rstrip("/")
            if "/" in trimmed:
                return trimmed.rsplit("/", 1)[0] + "/"
            return ""
        return single_dir

    def check_extract_conflicts(
        self, archive_path: str, out_dir: str, entries: Optional[list[str]] = None, create_subfolder: bool = False
    ) -> dict:
        target_root = self._resolve_extract_dir(archive_path, out_dir, create_subfolder)
        if not os.path.exists(target_root):
            return {"has_conflicts": False, "conflicts": [], "total_conflicts": 0}
        if self._loaded_archive == os.path.abspath(archive_path) and self._archive_entries:
            all_entries = self._archive_entries
        else:
            _, all_entries = prism.list_entries(archive_path)
        wanted_files = set(entries) if entries else None
        wanted_prefixes = [w for w in entries if w.endswith("/")] if entries else []
        conflicts = []
        total = 0
        for e in all_entries:
            p = e["path"]
            if wanted_files is not None and p not in wanted_files and not any(p.startswith(pref) for pref in wanted_prefixes):
                continue
            rel = p.lstrip("/\\").replace("/", os.sep)
            target = os.path.join(target_root, rel)
            if os.path.isfile(target):
                total += 1
                if len(conflicts) < 50:
                    conflicts.append({
                        "rel": p,
                        "target": target,
                        "existing_bytes": os.path.getsize(target),
                        "archive_bytes": e.get("size", 0),
                    })
        return {"has_conflicts": total > 0, "conflicts": conflicts, "total_conflicts": total}

    # ==================== LOCAL FILESYSTEM BROWSER ====================
    @staticmethod
    def _resolve_known_folder(alias: str) -> Optional[str]:
        key = (alias or "").strip().lower()
        if not key:
            return None
        home = str(Path.home())
        aliases: dict[str, tuple[list[str], str]] = {
            "downloads": (["{374DE290-123F-4565-9164-39C4925E467B}"], os.path.join(home, "Downloads")),
            "download": (["{374DE290-123F-4565-9164-39C4925E467B}"], os.path.join(home, "Downloads")),
            "dl": (["{374DE290-123F-4565-9164-39C4925E467B}"], os.path.join(home, "Downloads")),
            "documents": (["Personal"], os.path.join(home, "Documents")),
            "docs": (["Personal"], os.path.join(home, "Documents")),
            "doc": (["Personal"], os.path.join(home, "Documents")),
            "my documents": (["Personal"], os.path.join(home, "Documents")),
            "desktop": (["Desktop"], os.path.join(home, "Desktop")),
            "pictures": (["My Pictures"], os.path.join(home, "Pictures")),
            "photos": (["My Pictures"], os.path.join(home, "Pictures")),
            "pics": (["My Pictures"], os.path.join(home, "Pictures")),
            "images": (["My Pictures"], os.path.join(home, "Pictures")),
            "videos": (["My Video"], os.path.join(home, "Videos")),
            "movies": (["My Video"], os.path.join(home, "Videos")),
            "music": (["My Music"], os.path.join(home, "Music")),
            "home": ([], home),
            "user": ([], home),
            "profile": ([], home),
            "~": ([], home),
            "appdata": ([], os.environ.get("APPDATA", os.path.join(home, "AppData", "Roaming"))),
            "roaming": ([], os.environ.get("APPDATA", os.path.join(home, "AppData", "Roaming"))),
            "localappdata": ([], os.environ.get("LOCALAPPDATA", os.path.join(home, "AppData", "Local"))),
            "temp": ([], tempfile.gettempdir()),
            "tmp": ([], tempfile.gettempdir()),
            "onedrive": ([], os.environ.get("OneDrive", os.path.join(home, "OneDrive"))),
            "program files": ([], os.environ.get("ProgramFiles", r"C:\Program Files")),
            "programfiles": ([], os.environ.get("ProgramFiles", r"C:\Program Files")),
            "windows": ([], os.environ.get("SystemRoot", r"C:\Windows")),
            "win": ([], os.environ.get("SystemRoot", r"C:\Windows")),
        }
        spec = aliases.get(key)
        if not spec:
            return None
        reg_names, fallback = spec
        if sys.platform == "win32" and reg_names:
            try:
                import winreg
                subkey = r"Software\Microsoft\Windows\CurrentVersion\Explorer\User Shell Folders"
                with winreg.OpenKey(winreg.HKEY_CURRENT_USER, subkey) as k:
                    for rname in reg_names:
                        try:
                            val, _ = winreg.QueryValueEx(k, rname)
                            cand = os.path.expandvars(str(val))
                            if os.path.isdir(cand):
                                return cand
                        except OSError:
                            continue
            except Exception:
                pass
        return fallback

    def fs_resolve_path(self, raw_path: str) -> dict:
        s = (raw_path or "").strip().strip('"')
        if not s or s.lower() in ("drives", "my computer", "this pc"):
            return {"ok": True, "kind": "drives", "path": ""}
        known_full = self._resolve_known_folder(s)
        if known_full:
            expanded = known_full
        else:
            sep_idx = len(s)
            for ch in ("\\", "/"):
                idx = s.find(ch)
                if idx != -1 and idx < sep_idx:
                    sep_idx = idx
            head = s[:sep_idx]
            tail = s[sep_idx + 1:] if sep_idx < len(s) else ""
            known_head = self._resolve_known_folder(head)
            if known_head:
                expanded = os.path.join(known_head, tail) if tail else known_head
            else:
                expanded = os.path.expanduser(os.path.expandvars(s))
        if len(expanded) == 2 and expanded[1] == ":":
            expanded += os.sep
        abs_p = os.path.abspath(expanded)
        if not os.path.exists(abs_p):
            return {"ok": False, "error": f"Path not found: {abs_p}"}
        if os.path.isdir(abs_p):
            return {"ok": True, "kind": "dir", "path": abs_p}
        if abs_p.lower().endswith(".prism"):
            return {"ok": True, "kind": "prism", "path": abs_p}
        return {"ok": True, "kind": "file", "path": abs_p}

    def fs_list(self, path: str = "", query: str = "") -> dict:
        q = query.strip().lower()
        if not path:
            items = []
            for d in DiskSpaceGuard.list_drives():
                items.append({
                    "name": d["drive"],
                    "path": d["drive"],
                    "is_dir": True,
                    "is_prism": False,
                    "size": d["free_bytes"],
                    "mtime": 0,
                })
            return {"path": "", "parent": "", "items": items}

        abs_p = os.path.abspath(path)
        parent = os.path.dirname(abs_p)
        if parent == abs_p:
            parent = ""
        mode = self._settings.get("folder_size_mode", "auto")
        ev_sizes = self._folder_sizer.query_parent_instant(abs_p, mode=mode) if mode in ("auto", "everything") else {}
        dirs, files = [], []
        try:
            with os.scandir(abs_p) as it:
                for entry in it:
                    name = entry.name
                    if q and q not in name.lower():
                        continue
                    try:
                        is_d = entry.is_dir(follow_symlinks=False)
                        st = entry.stat(follow_symlinks=False)
                        mtime = int(st.st_mtime)
                        if is_d:
                            ev_sz = ev_sizes.get(FolderSizer._norm_path(entry.path))
                            if ev_sz is not None:
                                sz = ev_sz
                                size_src = "everything"
                            else:
                                cached = self._folder_sizer.get_cached_size(entry.path)
                                sz = cached[0] if cached else -1
                                size_src = cached[1] if cached else ""
                        else:
                            sz = st.st_size
                            size_src = ""
                    except OSError:
                        continue
                    rec = {
                        "name": name,
                        "path": entry.path,
                        "is_dir": is_d,
                        "is_prism": (not is_d) and name.lower().endswith(".prism"),
                        "size": sz,
                        "size_source": size_src,
                        "mtime": mtime,
                    }
                    (dirs if is_d else files).append(rec)
        except OSError as e:
            return {"path": abs_p, "parent": parent, "items": [], "error": str(e)}
        dirs.sort(key=lambda x: x["name"].lower())
        files.sort(key=lambda x: x["name"].lower())
        return {"path": abs_p, "parent": parent, "items": dirs + files}

    def fs_folder_sizes(self, request_id: int, paths: list[str]) -> dict:
        mode = self._settings.get("folder_size_mode", "auto")
        custom_es = self._settings.get("everything_path", "")
        self._folder_sizer.resolve_batch(
            request_id=request_id,
            paths=paths,
            mode=mode,
            custom_es_path=custom_es,
            on_size=lambda payload: self._emit("folder_size", payload),
            on_done=lambda payload: self._emit("folder_sizes_done", payload),
        )
        return {"ok": True}

    def fs_open_os(self, path: str) -> dict:
        if os.path.exists(path) and sys.platform == "win32":
            os.startfile(path)
            return {"ok": True}
        return {"ok": False, "error": "Not found"}

    def fs_open_in_explorer(self, path: str = "") -> dict:
        if sys.platform != "win32":
            return {"ok": False, "error": "Windows only"}
        if not path:
            subprocess.Popen(["explorer.exe", "shell:MyComputerFolder"])
            return {"ok": True}
        if not os.path.exists(path):
            return {"ok": False, "error": "Path not found"}
        if os.path.isfile(path):
            subprocess.Popen(["explorer.exe", f"/select,{os.path.abspath(path)}"])
        else:
            subprocess.Popen(["explorer.exe", os.path.abspath(path)])
        return {"ok": True}

    def copy_to_clipboard(self, text: str) -> dict:
        if sys.platform != "win32":
            return {"ok": False, "error": "Windows only"}
        try:
            subprocess.run(["clip.exe"], input=(text or "").encode("utf-16-le"), check=True, creationflags=_NO_WINDOW)
            return {"ok": True}
        except Exception as e:
            return {"ok": False, "error": str(e)}

    def fs_create_folder(self, parent_dir: str, name: str) -> dict:
        clean = (name or "").strip()
        if not clean or any(ch in clean for ch in '\\/:*?"<>|'):
            return {"ok": False, "error": "Invalid folder name"}
        if not parent_dir or not os.path.isdir(parent_dir):
            return {"ok": False, "error": "Invalid parent directory"}
        target = os.path.join(parent_dir, clean)
        if os.path.exists(target):
            return {"ok": False, "error": "Folder already exists"}
        try:
            os.makedirs(target, exist_ok=False)
            return {"ok": True, "path": target}
        except OSError as e:
            return {"ok": False, "error": str(e)}

    def inspect_paths(self, paths: list[str]) -> list[dict]:
        out = []
        for p in paths:
            ap = os.path.abspath(p)
            name = os.path.basename(ap) or ap
            if os.path.isdir(ap):
                cached = self._folder_sizer.get_cached_size(ap)
                out.append({"path": ap, "name": name, "is_dir": True, "size": cached[0] if cached else -1})
            elif os.path.isfile(ap):
                try:
                    sz = os.path.getsize(ap)
                except OSError:
                    sz = 0
                out.append({"path": ap, "name": name, "is_dir": False, "size": sz})
        return out

    def _run_list_entries_cancellable(self, archive_path: str) -> tuple[dict, list[dict]]:
        exe = prism.find_prism_exe()
        proc = subprocess.Popen(
            [exe, "l", archive_path],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            creationflags=_NO_WINDOW,
        )
        self._active_proc = proc
        try:
            out, err = proc.communicate()
        finally:
            if self._active_proc is proc:
                self._active_proc = None
        if proc.returncode != 0:
            raise RuntimeError((err or out or f"prism l failed with rc={proc.returncode}").strip())
        meta: dict = {}
        entries: list[dict] = []
        for line in out.splitlines():
            if line.startswith("META\t"):
                for kv in line.split("\t")[1:]:
                    if "=" in kv:
                        k, v = kv.split("=", 1)
                        try:
                            meta[k] = int(v)
                        except ValueError:
                            meta[k] = v
            elif line.startswith("ENTRY\t"):
                parts = line.split("\t")
                if len(parts) >= 4:
                    entries.append({
                        "path": parts[1],
                        "size": int(parts[2]),
                        "kind": parts[3],
                    })
        return meta, entries

    # ==================== ARCHIVE EXPLORER ====================
    def open_archive(self, archive_path: str) -> dict:
        if not os.path.exists(archive_path):
            return {"ok": False, "error": f"File not found: {archive_path}"}
        self._loaded_archive = os.path.abspath(archive_path)
        rec = [r for r in self._settings.get("recent_archives", []) if r != self._loaded_archive]
        rec.insert(0, self._loaded_archive)
        self.save_settings({"recent_archives": rec[:10]})

        meta = prism.read_metadata(self._loaded_archive)
        _, entries = self._run_list_entries_cancellable(self._loaded_archive)
        self._archive_meta = meta
        self._archive_entries = entries
        return {"ok": True, "meta": meta, "total_entries": len(entries)}

    def list_folder(self, prefix: str = "", query: str = "", page: int = 0, page_size: int = 200) -> dict:
        if not self._loaded_archive:
            return {"folders": [], "files": [], "total": 0}
        q = query.strip().lower()
        folders_set = {}
        files = []

        if q:
            for e in self._archive_entries:
                p = e["path"]
                if q in p.lower():
                    files.append({"name": os.path.basename(p), "path": p, "size": e["size"], "kind": e["kind"]})
        else:
            plen = len(prefix)
            for e in self._archive_entries:
                p = e["path"]
                if prefix and not p.startswith(prefix):
                    continue
                rest = p[plen:]
                if "/" in rest:
                    fname = rest.split("/", 1)[0]
                    fpath = prefix + fname + "/"
                    if fpath not in folders_set:
                        folders_set[fpath] = {"name": fname, "path": fpath, "size": 0, "count": 0}
                    folders_set[fpath]["size"] += e["size"]
                    folders_set[fpath]["count"] += 1
                else:
                    files.append({"name": rest, "path": p, "size": e["size"], "kind": e["kind"]})

        folders = sorted(folders_set.values(), key=lambda x: x["name"].lower())
        files.sort(key=lambda x: x["name"].lower())
        combined = [{"is_dir": True, **f} for f in folders] + [{"is_dir": False, **f} for f in files]
        total = len(combined)
        start = page * page_size
        return {"items": combined[start:start + page_size], "total": total, "prefix": prefix}

    def open_entry_direct(self, archive_path: str, entry_path: str, launch: bool = True) -> dict:
        """Extract a single entry to managed temp dir and open with default OS app."""
        clean_rel = entry_path.lstrip("/\\").replace("/", os.sep)
        out_file = str(self._temp_view_dir / clean_rel)
        os.makedirs(os.path.dirname(out_file), exist_ok=True)
        res = prism.extract_one(archive_path, entry_path, out_file, check=False)
        if res.returncode != 0:
            return {"ok": False, "error": res.stderr or res.stdout or "Extraction failed"}
        if launch and sys.platform == "win32":
            os.startfile(out_file)
        return {"ok": True, "path": out_file}

    # ==================== ASYNC OPERATIONS ====================
    def cancel_task(self) -> dict:
        self._cancel_requested = True
        self._scanner.cancel()
        try:
            media_opt.cancel_active_media_procs()
        except Exception:
            pass
        if self._running_proc:
            try:
                self._running_proc.terminate()
                self._running_proc.kill()
            except Exception:
                pass
        return {"ok": True}

    def _measure_total_bytes(self, paths: list[str]) -> int:
        total = 0
        for p in paths:
            if os.path.isfile(p):
                try:
                    total += os.path.getsize(p)
                except OSError:
                    pass
            elif os.path.isdir(p):
                res = self._folder_sizer.resolve_one(p, mode="native")
                if res:
                    total += res[0]
        return total

    def _run_prism_async(self, task_name: str, cmd: list[str], on_done=None, orig_bytes: int = 0, output_path: str = "", level: int = 5, archive_bytes: int = 0):
        if self._is_busy:
            return {"ok": False, "error": "Another operation is already running"}
        self._is_busy = True
        self._cancel_requested = False
        threading.Thread(
            target=self._run_prism_proc,
            args=(task_name, cmd, on_done, orig_bytes, output_path, level, True, None, 0, 1.0, archive_bytes),
            daemon=True,
        ).start()
        return {"ok": True}

    def _run_prism_proc(
        self,
        task_name: str,
        cmd: list[str],
        on_done=None,
        orig_bytes: int = 0,
        output_path: str = "",
        level: int = 5,
        emit_start: bool = True,
        start_time: Optional[float] = None,
        pct_offset: int = 0,
        pct_scale: float = 1.0,
        archive_bytes: int = 0,
    ):
        t0 = start_time if start_time is not None else time.perf_counter()
        state = {
            "pct": 5, "msg": task_name, "phase": "",
            "done_bytes": 0, "total_bytes": orig_bytes, "comp_bytes": 0,
            "has_real_bytes": False, "phase_t0": t0,
        }
        speed_samples: list[tuple[float, int]] = []
        stop_hb = threading.Event()

        def emit_progress():
            now = time.perf_counter()
            elapsed = max(0.01, now - t0)
            pct = min(99, max(0, pct_offset + int(state["pct"] * pct_scale)))
            total = state["total_bytes"] or orig_bytes
            if state["has_real_bytes"]:
                processed = min(state["done_bytes"], total) if total > 0 else state["done_bytes"]
            elif pct >= 95 and total > 0:
                processed = total
            else:
                processed = 0

            while len(speed_samples) > 1 and (now - speed_samples[0][0]) > 6.0:
                speed_samples.pop(0)
            speed_bps = 0.0
            if len(speed_samples) >= 2:
                old_t, old_b = speed_samples[0]
                dt_w = now - old_t
                if dt_w >= 0.25 and processed >= old_b and (now - speed_samples[-1][0]) <= 6.0:
                    speed_bps = (processed - old_b) / dt_w
            if speed_bps <= 0.0 and processed > 0:
                phase_el = max(0.01, now - state["phase_t0"])
                speed_bps = processed / phase_el

            eta_sec = ((total - processed) / speed_bps) if (speed_bps > 0 and total > processed) else 0.0
            disk_out_bytes = 0
            if output_path and os.path.isfile(output_path):
                try:
                    disk_out_bytes = os.path.getsize(output_path)
                except OSError:
                    pass
            out_bytes = max(disk_out_bytes, int(state.get("comp_bytes") or 0))
            if task_name == "extract" and out_bytes == 0 and processed > 0:
                out_bytes = processed
                ratio_pct = round(max(0.01, archive_bytes / total * 100.0), 2) if (archive_bytes > 0 and total > 0) else 100.0
            else:
                ratio_pct = round(max(0.01, out_bytes / processed * 100.0), 2) if (processed > 0 and out_bytes > 0) else 0.0
            self._emit("task_progress", {
                "task": task_name,
                "pct": pct,
                "msg": state["msg"],
                "elapsed": round(elapsed, 2),
                "orig_bytes": total,
                "processed_bytes": processed,
                "out_bytes": out_bytes,
                "ratio_pct": ratio_pct,
                "speed_bps": speed_bps,
                "eta_sec": round(eta_sec, 1),
                "level": level,
            })

        def heartbeat():
            while not stop_hb.wait(0.5):
                emit_progress()

        try:
            if emit_start:
                self._emit("task_start", {"task": task_name, "orig_bytes": orig_bytes, "level": level})
            hb = threading.Thread(target=heartbeat, daemon=True)
            hb.start()
            self._running_proc = subprocess.Popen(
                cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                text=True, encoding="utf-8", errors="replace", bufsize=1, creationflags=_NO_WINDOW | _NORMAL_PRIORITY
            )
            lines = []
            for line in self._running_proc.stdout:
                s = line.strip()
                if s.startswith("[PROGRESS]"):
                    m = re.match(r"\[PROGRESS\]\s+(\d+)\s+([^\d\s]+(?:\s+[^\d\s]+)*)(?:\s+(\d+)\s+(\d+)(?:\s+(\d+))?)?$", s)
                    if not m:
                        m = re.match(r"\[PROGRESS\]\s+(\d+)\s+(.*?)(?:\s+(\d+)\s+(\d+)(?:\s+(\d+))?)?$", s)
                    if m:
                        new_msg = (m.group(2) or task_name).strip()
                        state["pct"] = int(m.group(1))
                        state["msg"] = new_msg
                        if new_msg != state["phase"]:
                            prev_phase = state["phase"]
                            state["phase"] = new_msg
                            state["phase_t0"] = time.perf_counter()
                            speed_samples.clear()
                            if new_msg in ("Preconditioning", "Compressing") and prev_phase in ("", "Scanning/Packing", "Packing", "Preconditioning"):
                                state["done_bytes"] = 0
                                state["has_real_bytes"] = False
                        if m.group(3) is not None and m.group(4) is not None:
                            now_s = time.perf_counter()
                            done_b = int(m.group(3))
                            tot_b = int(m.group(4))
                            if m.group(5) is not None:
                                state["comp_bytes"] = int(m.group(5))
                            state["done_bytes"] = done_b
                            if tot_b > 0:
                                state["total_bytes"] = tot_b
                            state["has_real_bytes"] = True
                            speed_samples.append((now_s, done_b))
                            while len(speed_samples) > 2 and (now_s - speed_samples[0][0]) > 4.0:
                                speed_samples.pop(0)
                        emit_progress()
                elif s:
                    lines.append(s)
                    self._emit("log", {"line": s})
            rc = self._running_proc.wait()
            stop_hb.set()
            self._running_proc = None
            elapsed = max(0.01, round(time.perf_counter() - t0, 2))
            ok = (rc == 0) and not self._cancel_requested
            extra = on_done() if (ok and on_done) else {}
            out_bytes = extra.get("out_bytes", extra.get("archive_bytes", 0))
            ratio_pct = extra.get("ratio_pct") if extra.get("ratio_pct") is not None else ((out_bytes / orig_bytes * 100.0) if (orig_bytes > 0 and out_bytes > 0) else 0.0)
            savings_pct = (100.0 - ratio_pct) if ratio_pct > 0 else 0.0
            avg_speed_bps = (orig_bytes / elapsed) if (orig_bytes > 0 and elapsed > 0) else 0.0
            self._emit("task_done", {
                "task": task_name, "ok": ok, "cancelled": self._cancel_requested,
                "elapsed": elapsed, "orig_bytes": orig_bytes, "out_bytes": out_bytes,
                "ratio_pct": round(ratio_pct, 2), "savings_pct": round(savings_pct, 2),
                "avg_speed_bps": avg_speed_bps,
                "error": "" if ok else ("\n".join(lines[-5:]) or f"Exit code {rc}"),
                **extra,
            })
        except Exception as e:
            stop_hb.set()
            self._emit("task_done", {"task": task_name, "ok": False, "error": str(e), "elapsed": round(time.perf_counter() - t0, 2)})
        finally:
            stop_hb.set()
            self._is_busy = False
            self._running_proc = None

    def scan_media_in_sources(self, sources: list[str]) -> dict:
        return media_opt.scan_media_in_sources(sources)

    def _encode_file_data_url(self, file_path: str, mime: str) -> str:
        with open(file_path, "rb") as fp:
            b64 = base64.b64encode(fp.read()).decode("ascii")
        return f"data:{mime};base64,{b64}"

    def _make_video_poster(self, video_path: str, cache_dir: Path, ffmpeg: str, max_dim: int = 640) -> str:
        if not ffmpeg:
            return ""
        key = hashlib.sha1(f"{os.path.abspath(video_path)}|{max_dim}".encode("utf-8")).hexdigest()[:16]
        poster_p = cache_dir / f"vp_{key}.jpg"
        if not poster_p.is_file():
            for ss in ("00:00:01", "00:00:00"):
                subprocess.run(
                    [
                        ffmpeg, "-y", "-hide_banner", "-loglevel", "error",
                        "-ss", ss, "-i", video_path, "-vframes", "1",
                        "-vf", f"scale='min({max_dim},iw)':-2", str(poster_p),
                    ],
                    capture_output=True, timeout=8, creationflags=_NO_WINDOW,
                )
                if poster_p.is_file() and poster_p.stat().st_size > 0:
                    break
        if poster_p.is_file() and poster_p.stat().st_size > 0:
            return self._encode_file_data_url(str(poster_p), "image/jpeg")
        return ""

    def get_media_preview(self, path: str, max_dim: int = 960) -> dict:
        if not path or not os.path.exists(path):
            return {"ok": False, "error": "Not found"}
        ap = os.path.abspath(path)
        name = os.path.basename(ap) or ap
        cache_dir = self._temp_view_dir / "previews"
        cache_dir.mkdir(parents=True, exist_ok=True)
        caps = media_opt.detect_media_capabilities()
        ffmpeg = caps.get("ffmpeg", "")
        ffprobe = caps.get("ffprobe", "")
        djxl = caps.get("djxl", "")

        img_mimes = {
            ".jpg": "image/jpeg", ".jpeg": "image/jpeg", ".png": "image/png",
            ".webp": "image/webp", ".gif": "image/gif", ".bmp": "image/bmp",
        }
        vid_exts = {".mp4", ".mov", ".mkv", ".avi", ".m4v", ".webm"}
        playable_vids = {".mp4", ".webm", ".mov", ".m4v"}

        if os.path.isdir(ap):
            img_count = 0
            vid_count = 0
            sample_paths: list[tuple[str, str]] = []
            seen = 0
            for dp, dirs, fns in os.walk(ap):
                rel = os.path.relpath(dp, ap)
                depth = 0 if rel == "." else rel.count(os.sep) + 1
                if depth >= 2:
                    dirs[:] = []
                for fn in sorted(fns):
                    seen += 1
                    if seen > 500:
                        break
                    ext = os.path.splitext(fn)[1].lower()
                    fp = os.path.join(dp, fn)
                    if ext in img_mimes or ext == ".jxl":
                        img_count += 1
                        if len(sample_paths) < 6:
                            sample_paths.append((fp, "image"))
                    elif ext in vid_exts:
                        vid_count += 1
                        if len(sample_paths) < 6:
                            sample_paths.append((fp, "video"))
                if seen > 500:
                    break
            samples = []
            for sp, kind in sample_paths:
                thumb = ""
                if kind == "image":
                    prev = self.get_media_preview(sp, max_dim=240)
                    thumb = prev.get("data_url", "")
                else:
                    thumb = self._make_video_poster(sp, cache_dir, ffmpeg, max_dim=240)
                samples.append({
                    "name": os.path.basename(sp),
                    "path": sp,
                    "kind": kind,
                    "thumb_data_url": thumb,
                })
            return {
                "ok": True,
                "kind": "folder",
                "name": name,
                "path": ap,
                "image_count": img_count,
                "video_count": vid_count,
                "samples": samples,
            }

        ext = os.path.splitext(ap)[1].lower()
        sz = os.path.getsize(ap)
        if ext == ".jxl":
            key = hashlib.sha1(ap.encode("utf-8")).hexdigest()[:16]
            out_png = cache_dir / f"jxl_{key}.png"
            if not out_png.is_file() and djxl:
                subprocess.run([djxl, ap, str(out_png)], capture_output=True, timeout=8, creationflags=_NO_WINDOW)
            if out_png.is_file() and out_png.stat().st_size > 0:
                return {
                    "ok": True, "kind": "image", "name": name, "path": ap, "size_bytes": sz,
                    "data_url": self._encode_file_data_url(str(out_png), "image/png"),
                }
            return {"ok": True, "kind": "other", "name": name, "path": ap, "size_bytes": sz}

        if ext in img_mimes:
            if sz <= 3 * 1024 * 1024 or not ffmpeg:
                return {
                    "ok": True, "kind": "image", "name": name, "path": ap, "size_bytes": sz,
                    "data_url": self._encode_file_data_url(ap, img_mimes[ext]),
                }
            key = hashlib.sha1(f"{ap}|{max_dim}".encode("utf-8")).hexdigest()[:16]
            scaled = cache_dir / f"im_{key}.jpg"
            if not scaled.is_file():
                subprocess.run(
                    [ffmpeg, "-y", "-hide_banner", "-loglevel", "error", "-i", ap, "-vf", f"scale='min({max_dim},iw)':-2", str(scaled)],
                    capture_output=True, timeout=8, creationflags=_NO_WINDOW,
                )
            if scaled.is_file() and scaled.stat().st_size > 0:
                return {
                    "ok": True, "kind": "image", "name": name, "path": ap, "size_bytes": sz,
                    "data_url": self._encode_file_data_url(str(scaled), "image/jpeg"),
                }
            return {
                "ok": True, "kind": "image", "name": name, "path": ap, "size_bytes": sz,
                "data_url": self._encode_file_data_url(ap, img_mimes[ext]),
            }

        if ext in vid_exts:
            width = height = 0
            duration = 0.0
            codec = ""
            bit_rate = 0
            if ffprobe:
                try:
                    pr = subprocess.run(
                        [ffprobe, "-v", "error", "-select_streams", "v:0", "-show_entries", "stream=codec_name,width,height,bit_rate,duration", "-show_entries", "format=duration", "-of", "json", ap],
                        capture_output=True, text=True, timeout=6, creationflags=_NO_WINDOW,
                    )
                    if pr.returncode == 0 and pr.stdout.strip():
                        pd = json.loads(pr.stdout)
                        st = (pd.get("streams") or [{}])[0]
                        fmt = pd.get("format") or {}
                        codec = str(st.get("codec_name", ""))
                        width = int(st.get("width") or 0)
                        height = int(st.get("height") or 0)
                        bit_rate = int(st.get("bit_rate") or 0)
                        duration = float(st.get("duration") or fmt.get("duration") or 0.0)
                except Exception:
                    pass
            poster = self._make_video_poster(ap, cache_dir, ffmpeg, max_dim=min(640, max_dim))
            video_url = self._media_server.register(ap) if ext in playable_vids else ""
            return {
                "ok": True,
                "kind": "video",
                "name": name,
                "path": ap,
                "size_bytes": sz,
                "poster_data_url": poster,
                "video_url": video_url,
                "width": width,
                "height": height,
                "codec": codec,
                "duration": round(duration, 1),
                "bit_rate": bit_rate,
            }

        return {"ok": True, "kind": "other", "name": name, "path": ap, "size_bytes": sz}

    def inspect_repack_archive(self, archive_path: str, output_dir: str = "") -> dict:
        try:
            return repacker.inspect_archive_for_repack(archive_path, output_dir=output_dir)
        except Exception as exc:
            return {"ok": False, "error": str(exc)}

    def start_repack_archive(
        self,
        archive_path: str,
        output_dir: str = "",
        mode: str = "single_streaming",
        level: int = 5,
        image_mode: str = "off",
        video_mode: str = "off",
        orig_policy: str = "keep",
        threads: int = 0,
        audio_mode: str = "off",
        enable_ptns: bool = True,
    ) -> dict:
        eff_threads = int(threads or self._settings.get("default_threads", 0) or 0)
        if eff_threads <= 0:
            eff_threads = default_cpu_threads(self._cpu_info["logical_threads"])
        if not archive_path or not os.path.isfile(archive_path):
            return {"ok": False, "error": f"Archive not found: {archive_path}"}
        if self._is_busy:
            return {"ok": False, "error": "Another task is already running"}
        self._is_busy = True
        self._cancel_requested = False

        def worker():
            t_start = time.perf_counter()
            try:
                arc_sz = os.path.getsize(archive_path)
                self._emit("task_start", {"task": "repack", "orig_bytes": arc_sz, "level": int(level)})
                self._emit("log", {"line": f"Starting archive recompress ({mode}, L{int(level)}, img={image_mode}, vid={video_mode}): {archive_path}"})
                self._emit("task_progress", {
                    "task": "repack", "pct": 1, "msg": "Inspecting archive...",
                    "elapsed": 0.0, "orig_bytes": arc_sz, "processed_bytes": 0, "out_bytes": 0, "speed_bps": 0, "eta_sec": 0, "ratio_pct": 0,
                })
                def _on_stats(st: dict):
                    el = round(time.perf_counter() - t_start, 2)
                    ob = int(st.get("orig_bytes") or arc_sz)
                    pb = int(st.get("processed_bytes") or 0)
                    outb = int(st.get("out_bytes") or 0)
                    sp = float(st.get("speed_bps") or (pb / el if el > 0 else 0.0))
                    eta = float(st.get("total_eta_sec") or st.get("eta_sec") or (((ob - pb) / sp) if (sp > 0 and ob > pb) else 0.0))
                    rat = float(st.get("ratio_pct") or ((outb / pb * 100.0) if pb > 0 and outb > 0 else 0.0))
                    self._emit("task_progress", {
                        "task": "repack",
                        "pct": int(st.get("pct", 0)),
                        "msg": st.get("msg", "Recompressing..."),
                        "elapsed": el,
                        "total_elapsed": el,
                        "orig_bytes": ob,
                        "processed_bytes": pb,
                        "out_bytes": outb,
                        "speed_bps": sp,
                        "eta_sec": round(eta, 1),
                        "total_eta_sec": round(eta, 1),
                        "step_elapsed": round(float(st.get("step_elapsed") or 0.0), 2),
                        "step_eta_sec": round(float(st.get("step_eta_sec") or 0.0), 1),
                        "step_pct": int(st.get("step_pct") or 0),
                        "ratio_pct": round(rat, 2),
                    })
                res = repacker.repack_archive_streaming(
                    archive_path,
                    output_dir=output_dir,
                    mode=mode,
                    level=int(level),
                    image_mode=image_mode,
                    video_mode=video_mode,
                    orig_policy=orig_policy,
                    stats_cb=_on_stats,
                    cancel_check=lambda: self._cancel_requested,
                    log_cb=lambda msg: self._emit("log", {"line": msg}),
                    threads=eff_threads,
                    audio_mode=audio_mode,
                    enable_ptns=enable_ptns,
                )
                elapsed = round(time.perf_counter() - t_start, 2)
                ob = int(res.get("orig_bytes") or arc_sz)
                outb = int(res.get("out_bytes") or 0)
                rat = round(outb / ob * 100.0, 2) if ob > 0 and outb > 0 else 0.0
                avg_sp = (ob / elapsed) if elapsed > 0 else 0.0
                self._emit("task_done", {
                    "task": "repack", "ok": True, "error": "", "elapsed": elapsed,
                    "orig_bytes": ob, "out_bytes": outb, "ratio_pct": rat, "avg_speed_bps": avg_sp,
                    **res,
                })
            except Exception as exc:
                elapsed = round(time.perf_counter() - t_start, 2)
                self._emit("log", {"line": f"Repack error: {exc}"})
                self._emit("task_done", {"task": "repack", "ok": False, "error": str(exc), "elapsed": elapsed})
            finally:
                self._is_busy = False

        threading.Thread(target=worker, daemon=True).start()
        return {"ok": True}

    def inspect_archive_media(self, archive_path: str) -> dict:
        if not archive_path or not os.path.isfile(archive_path):
            return {"has_media_manifest": False, "has_restorable_images": False}
        try:
            if self._loaded_archive == os.path.abspath(archive_path) and self._archive_entries:
                entries = self._archive_entries
            else:
                _, entries = self._run_list_entries_cancellable(archive_path)
            has_manifest = any(e["path"].endswith(media_opt.MANIFEST_NAME) for e in entries)
            jxl_count = sum(1 for e in entries if e["path"].lower().endswith(".jxl"))
            webp_count = sum(1 for e in entries if e["path"].lower().endswith(".webp"))
            vid_count = sum(1 for e in entries if os.path.splitext(e["path"])[1].lower() in (".mp4", ".mkv", ".mov"))
            image_count = jxl_count + webp_count
            image_codecs = [c for c, n in (("jxl", jxl_count), ("webp", webp_count)) if n > 0]
            video_count = vid_count if has_manifest else 0
            video_codecs = ["av1/hevc"] if video_count > 0 else []
            return {
                "has_media_manifest": has_manifest,
                "has_restorable_images": image_count > 0,
                "image_count": image_count,
                "video_count": video_count,
                "image_codecs": image_codecs,
                "video_codecs": video_codecs,
            }
        except Exception:
            return {"has_media_manifest": False, "has_restorable_images": False}

    def start_compress(
        self,
        sources: list[str],
        output_archive: str,
        level: int = 5,
        overwrite_mode: str = "overwrite",
        embed_meta: bool = True,
        auto_verify: bool = True,
        image_mode: str = "off",
        video_mode: str = "off",
        threads: int = 0,
        audio_mode: str = "off",
        enable_ptns: bool = True,
    ) -> dict:
        if not sources:
            return {"ok": False, "error": "No input files or folders selected"}
        if self._is_busy:
            return {"ok": False, "error": "Another task is already running"}
        self._is_busy = True
        self._cancel_requested = False

        def worker():
            stage_dir: Optional[str] = None
            try:
                self._emit("task_start", {"task": "compress", "orig_bytes": 0, "level": int(level)})
                self._emit("task_progress", {
                    "task": "compress", "pct": 2, "msg": "Scanning input files...",
                    "elapsed": 0, "orig_bytes": 0, "processed_bytes": 0, "out_bytes": 0, "speed_bps": 0, "eta_sec": 0, "level": int(level),
                })
                orig_bytes = self._measure_total_bytes(sources)
                src = sources[0]
                t_start = time.perf_counter()
                eff_threads = int(threads or self._settings.get("default_threads", 0) or 0)
                if eff_threads <= 0:
                    eff_threads = default_cpu_threads(self._cpu_info["logical_threads"])
                has_media_opt = image_mode != "off" or video_mode != "off" or audio_mode != "off"
                actual_media_staged = False
                if has_media_opt:
                    self._emit("log", {"line": f"Optimizing media (images={image_mode}, videos={video_mode}, audio={audio_mode})..."})
                    stage_dir = str(self._temp_view_dir / f"media_stage_{uuid.uuid4().hex[:6]}")
                    def on_media_stats(st: dict):
                        self._emit("task_progress", {
                            "task": st.get("task", "Media Optimize"),
                            "pct": 2 + int(st.get("pct", 0) * 0.48),
                            "msg": st.get("msg", "Optimizing media..."),
                            "elapsed": st.get("elapsed", 0),
                            "orig_bytes": st.get("orig_bytes", orig_bytes),
                            "processed_bytes": st.get("processed_bytes", 0),
                            "out_bytes": st.get("out_bytes", 0),
                            "ratio_pct": st.get("ratio_pct", 0),
                            "speed_bps": st.get("speed_bps", 0),
                            "eta_sec": st.get("eta_sec", 0),
                            "level": int(level),
                        })
                    staged_src, m_stat = media_opt.prepare_media_stage(
                        sources, stage_dir, image_mode=image_mode, video_mode=video_mode,
                        stats_cb=on_media_stats, cancel_check=lambda: self._cancel_requested,
                        audio_mode=audio_mode, threads=eff_threads, allow_skip_stage=True,
                    )
                    if self._cancel_requested or m_stat.get("cancelled"):
                        self._emit("task_done", {"task": "compress", "ok": False, "cancelled": True, "elapsed": round(time.perf_counter() - t_start, 2), "error": "Cancelled"})
                        return
                    if m_stat.get("converted_count", 0) > 0:
                        saved_mb = (m_stat["orig_bytes"] - m_stat["new_bytes"]) / 1048576.0
                        self._emit("log", {"line": f"Optimized {m_stat['converted_count']} media file(s), saved {saved_mb:.2f} MB before packing"})
                    if m_stat.get("skipped_stage"):
                        src = staged_src
                        if stage_dir and os.path.isdir(stage_dir):
                            shutil.rmtree(stage_dir, ignore_errors=True)
                        stage_dir = None
                    else:
                        src = staged_src
                        actual_media_staged = True
                elif len(sources) > 1:
                    stage = self._temp_view_dir / f"pack_{uuid.uuid4().hex[:6]}"
                    stage.mkdir(parents=True, exist_ok=True)
                    stage_dir = str(stage)
                    def _stage_copy_file(sp: str, dp: str):
                        try:
                            os.link(sp, dp)
                        except OSError:
                            shutil.copy2(sp, dp)
                    for s in sources:
                        dst = stage / os.path.basename(s)
                        if os.path.isdir(s):
                            shutil.copytree(s, dst, copy_function=_stage_copy_file)
                        else:
                            _stage_copy_file(s, str(dst))
                    src = stage_dir

                exe = prism.find_prism_exe()
                ow_flag = "-n" if overwrite_mode == "skip" else "-y"
                cmd = [exe, "c", src, output_archive, "--level", str(int(level)), "--threads", str(eff_threads), ow_flag]
                if embed_meta:
                    cmd.append("--meta")
                if not enable_ptns:
                    cmd.append("--no-ptns")

                def after():
                    res = {"output_archive": output_archive, "archive_bytes": os.path.getsize(output_archive)}
                    if auto_verify:
                        self._emit("task_progress", {
                            "task": "compress", "pct": 98, "msg": "Verifying SHA-256...",
                            "elapsed": 0, "orig_bytes": orig_bytes, "processed_bytes": orig_bytes,
                            "out_bytes": res["archive_bytes"], "ratio_pct": round(res["archive_bytes"] / orig_bytes * 100.0, 2) if orig_bytes > 0 else 0.0,
                            "speed_bps": 0, "eta_sec": 0, "level": int(level),
                        })
                        vr = prism.verify_bench(output_archive, compute_sha256=True, threads=eff_threads)
                        res["verified"] = vr.get("ok", False)
                    return res

                self._run_prism_proc(
                    "compress",
                    cmd,
                    on_done=after,
                    orig_bytes=orig_bytes,
                    output_path=output_archive,
                    level=int(level),
                    emit_start=False,
                    start_time=t_start,
                    pct_offset=50 if actual_media_staged else 0,
                    pct_scale=0.48 if actual_media_staged else 1.0,
                )
            except Exception as e:
                self._emit("task_done", {"task": "compress", "ok": False, "error": str(e), "elapsed": 0})
            finally:
                self._is_busy = False
                if stage_dir and os.path.isdir(stage_dir):
                    shutil.rmtree(stage_dir, ignore_errors=True)

        threading.Thread(target=worker, daemon=True).start()
        return {"ok": True}

    def start_extract(
        self,
        archive_path: str,
        out_dir: str,
        entries: Optional[list[str]] = None,
        overwrite_mode: str = "overwrite",
        create_subfolder: bool = False,
        restore_images: bool = False,
        restore_videos: bool = False,
    ) -> dict:
        exe = prism.find_prism_exe()
        ow_flag = "-n" if overwrite_mode == "skip" else "-y"
        target_dir = self._resolve_extract_dir(archive_path, out_dir, create_subfolder, entries)
        strip_prefix = self._resolve_strip_prefix(entries, create_subfolder)
        meta: dict = {}
        try:
            meta = prism.read_metadata(archive_path)
        except Exception:
            pass
        orig_bytes = meta.get("orig_bytes", 0)
        if entries and self._loaded_archive == os.path.abspath(archive_path) and self._archive_entries:
            wanted_files = set(entries)
            wanted_prefixes = [w for w in entries if w.endswith("/")]
            sel_bytes = sum(
                int(e.get("size", 0))
                for e in self._archive_entries
                if e["path"] in wanted_files or any(e["path"].startswith(pref) for pref in wanted_prefixes)
            )
            if sel_bytes > 0:
                orig_bytes = sel_bytes
        if entries:
            cmd = [exe, "xm", archive_path, target_dir, *entries, ow_flag]
            if strip_prefix:
                cmd.extend(["--strip-prefix", strip_prefix])
        elif meta and meta.get("is_dir") is False:
            os.makedirs(target_dir, exist_ok=True)
            pmet_src = (meta.get("pmet") or {}).get("source_name") or meta.get("source_name") or ""
            src_name = os.path.basename(pmet_src) or Path(archive_path).stem or "extracted"
            cmd = [exe, "d", archive_path, os.path.join(target_dir, src_name), ow_flag]
        else:
            cmd = [exe, "d", archive_path, target_dir, ow_flag]

        arc_bytes = int(meta.get("archive_bytes") or 0)
        if arc_bytes <= 0 and os.path.isfile(archive_path):
            try:
                arc_bytes = os.path.getsize(archive_path)
            except OSError:
                arc_bytes = 0

        def after_extract():
            mpath = os.path.join(target_dir, media_opt.MANIFEST_NAME)
            if os.path.isfile(mpath) or restore_images or restore_videos:
                def on_restore_stats(st: dict):
                    self._emit("task_progress", {
                        "task": st.get("task", "Restoring media"),
                        "pct": min(99, 85 + int(st.get("pct", 0) * 0.14)),
                        "msg": st.get("msg", "Restoring media..."),
                        "elapsed": st.get("elapsed", 0),
                        "orig_bytes": st.get("orig_bytes", orig_bytes),
                        "processed_bytes": st.get("processed_bytes", 0),
                        "out_bytes": st.get("out_bytes", 0),
                        "ratio_pct": st.get("ratio_pct", 0),
                        "speed_bps": st.get("speed_bps", 0),
                        "eta_sec": st.get("eta_sec", 0),
                    })
                r_res = media_opt.restore_extracted_media(
                    target_dir,
                    restore_images=restore_images,
                    restore_videos=restore_videos,
                    stats_cb=on_restore_stats,
                    cancel_check=lambda: self._cancel_requested,
                )
                if r_res.get("restored", 0) > 0:
                    self._emit("log", {"line": f"Restored {r_res['restored']} media file(s) to original format"})
            ext_ratio = round(max(0.01, arc_bytes / orig_bytes * 100.0), 2) if (arc_bytes > 0 and orig_bytes > 0) else 100.0
            return {"out_dir": target_dir, "out_bytes": orig_bytes, "ratio_pct": ext_ratio}

        return self._run_prism_async("extract", cmd, on_done=after_extract, orig_bytes=orig_bytes, archive_bytes=arc_bytes)

    def start_media_reencode(
        self,
        sources: list[str],
        output_dir: str = "",
        image_mode: str = "hybrid",
        video_mode: str = "visual_lossless",
        output_mode: str = "folder",
        copy_non_media: bool = True,
        write_manifest: bool = True,
        audio_mode: str = "off",
    ) -> dict:
        if not sources:
            return {"ok": False, "error": "No input files or folders selected"}
        if output_mode == "folder" and not output_dir:
            return {"ok": False, "error": "Output folder is required"}
        if self._is_busy:
            return {"ok": False, "error": "Another task is already running"}
        self._is_busy = True
        self._cancel_requested = False

        def worker():
            t0 = time.perf_counter()
            try:
                orig_bytes = self._measure_total_bytes(sources)
                self._emit("task_start", {"task": "media_reencode", "orig_bytes": orig_bytes, "level": 0})
                self._emit("log", {"line": f"Starting standalone media re-encode (images={image_mode}, videos={video_mode}, mode={output_mode})..."})
                def on_stats(st: dict):
                    self._emit("task_progress", {
                        "task": st.get("task", "Re-encoding media"),
                        "pct": st.get("pct", 0),
                        "msg": st.get("msg", "Re-encoding media..."),
                        "elapsed": st.get("elapsed", 0),
                        "orig_bytes": st.get("orig_bytes", orig_bytes),
                        "processed_bytes": st.get("processed_bytes", 0),
                        "out_bytes": st.get("out_bytes", 0),
                        "ratio_pct": st.get("ratio_pct", 0),
                        "speed_bps": st.get("speed_bps", 0),
                        "eta_sec": st.get("eta_sec", 0),
                    })
                res = media_opt.reencode_standalone(
                    sources,
                    output_dir=output_dir,
                    image_mode=image_mode,
                    video_mode=video_mode,
                    output_mode=output_mode,
                    copy_non_media=copy_non_media,
                    write_manifest=write_manifest,
                    stats_cb=on_stats,
                    cancel_check=lambda: self._cancel_requested,
                    audio_mode=audio_mode,
                )
                elapsed = max(0.01, round(time.perf_counter() - t0, 2))
                cancelled = bool(self._cancel_requested or res.get("cancelled"))
                if cancelled:
                    self._emit("task_done", {"task": "media_reencode", "ok": False, "cancelled": True, "elapsed": elapsed, "error": "Cancelled"})
                    return
                in_b = res.get("orig_bytes", 0)
                out_b = res.get("new_bytes", 0)
                ratio_pct = round(out_b / in_b * 100.0, 2) if in_b > 0 and out_b > 0 else 0.0
                savings_pct = round(100.0 - ratio_pct, 2) if ratio_pct > 0 else 0.0
                total_proc = res.get("total_media_bytes", orig_bytes) or in_b
                avg_speed = (total_proc / elapsed) if elapsed > 0 else 0.0
                self._emit("log", {"line": f"Re-encoded {res.get('converted_count', 0)} file(s), skipped {res.get('skipped_count', 0)} in {elapsed}s"})
                self._emit("task_done", {
                    "task": "media_reencode",
                    "ok": True,
                    "cancelled": False,
                    "elapsed": elapsed,
                    "orig_bytes": in_b,
                    "out_bytes": out_b,
                    "ratio_pct": ratio_pct,
                    "savings_pct": savings_pct,
                    "avg_speed_bps": avg_speed,
                    "converted_count": res.get("converted_count", 0),
                    "skipped_count": res.get("skipped_count", 0),
                    "output_dir": res.get("output_dir", output_dir),
                })
            except Exception as e:
                self._emit("task_done", {"task": "media_reencode", "ok": False, "error": str(e), "elapsed": round(time.perf_counter() - t0, 2)})
            finally:
                self._is_busy = False

        threading.Thread(target=worker, daemon=True).start()
        return {"ok": True}

    def start_media_restore(
        self,
        sources: list[str],
        output_dir: str = "",
        restore_images: bool = True,
        restore_videos: bool = False,
        output_mode: str = "folder",
        restore_audio: bool = False,
    ) -> dict:
        if not sources:
            return {"ok": False, "error": "No input files or folders selected"}
        if output_mode == "folder" and not output_dir:
            return {"ok": False, "error": "Output folder is required"}
        if self._is_busy:
            return {"ok": False, "error": "Another task is already running"}
        self._is_busy = True
        self._cancel_requested = False

        def worker():
            t0 = time.perf_counter()
            try:
                orig_bytes = self._measure_total_bytes(sources)
                self._emit("task_start", {"task": "media_restore", "orig_bytes": orig_bytes, "level": 0})
                self._emit("log", {"line": f"Restoring media to original formats (images={restore_images}, videos={restore_videos}, mode={output_mode})..."})
                def on_stats(st: dict):
                    self._emit("task_progress", {
                        "task": st.get("task", "Restoring media"),
                        "pct": st.get("pct", 0),
                        "msg": st.get("msg", "Restoring media..."),
                        "elapsed": st.get("elapsed", 0),
                        "orig_bytes": st.get("orig_bytes", orig_bytes),
                        "processed_bytes": st.get("processed_bytes", 0),
                        "out_bytes": st.get("out_bytes", 0),
                        "ratio_pct": st.get("ratio_pct", 0),
                        "speed_bps": st.get("speed_bps", 0),
                        "eta_sec": st.get("eta_sec", 0),
                    })
                res = media_opt.restore_standalone(
                    sources,
                    output_dir=output_dir,
                    restore_images=restore_images,
                    restore_videos=restore_videos,
                    output_mode=output_mode,
                    stats_cb=on_stats,
                    cancel_check=lambda: self._cancel_requested,
                    restore_audio=restore_audio,
                )
                elapsed = max(0.01, round(time.perf_counter() - t0, 2))
                cancelled = bool(self._cancel_requested or res.get("cancelled"))
                if cancelled:
                    self._emit("task_done", {"task": "media_restore", "ok": False, "cancelled": True, "elapsed": elapsed, "error": "Cancelled"})
                    return
                in_b = res.get("orig_bytes", 0)
                out_b = res.get("new_bytes", 0)
                ratio_pct = round(out_b / in_b * 100.0, 2) if in_b > 0 and out_b > 0 else 0.0
                avg_speed = (in_b / elapsed) if (in_b > 0 and elapsed > 0) else 0.0
                self._emit("log", {"line": f"Restored {res.get('restored', 0)} media file(s) in {elapsed}s"})
                self._emit("task_done", {
                    "task": "media_restore",
                    "ok": True,
                    "cancelled": False,
                    "elapsed": elapsed,
                    "orig_bytes": in_b,
                    "out_bytes": out_b,
                    "ratio_pct": ratio_pct,
                    "savings_pct": round(100.0 - ratio_pct, 2) if ratio_pct > 0 else 0.0,
                    "avg_speed_bps": avg_speed,
                    "restored": res.get("restored", 0),
                    "output_dir": res.get("output_dir", output_dir),
                })
            except Exception as e:
                self._emit("task_done", {"task": "media_restore", "ok": False, "error": str(e), "elapsed": round(time.perf_counter() - t0, 2)})
            finally:
                self._is_busy = False

        threading.Thread(target=worker, daemon=True).start()
        return {"ok": True}

    def start_verify(self, archive_path: str) -> dict:
        exe = prism.find_prism_exe()
        orig_bytes = 0
        try:
            orig_bytes = prism.read_metadata(archive_path).get("orig_bytes", 0)
        except Exception:
            pass
        return self._run_prism_async("verify", [exe, "t", archive_path, "--sha256"], orig_bytes=orig_bytes)

    # ==================== STORAGE OPTIMIZER & VAULT ====================
    def get_quick_folders(self) -> list[dict]:
        folders = []
        home = Path.home()
        for label, p in [
            ("Downloads", home / "Downloads"),
            ("Pictures", home / "Pictures"),
            ("Videos", home / "Videos"),
            ("Documents", home / "Documents"),
            ("Desktop", home / "Desktop"),
            ("Games", Path(r"C:\games")),
        ]:
            if p.exists():
                folders.append({"label": label, "path": str(p)})
        for d in DiskSpaceGuard.list_drives():
            folders.append({"label": f"Drive {d['drive']}", "path": d["drive"]})
        return folders

    def get_disk_status(self, path: str = "") -> dict:
        return DiskSpaceGuard.check_space(path or os.path.expanduser("~"), 0, headroom_bytes=0)

    def plan_batch_space(self, items: list[dict], dest_dir: str = "", free_immediately: bool = False) -> dict:
        return DiskSpaceGuard.plan_low_storage_batch(items, dest_dir or os.path.expanduser("~"), free_immediately=free_immediately)

    def start_cold_scan(self, roots: list[str], min_age_days: int = 30, min_size_mb: float = 5.0, include_archives: bool = True, scan_folders: bool = True, include_media: bool = True) -> dict:
        def worker():
            res = self._scanner.scan(
                roots, min_age_days=min_age_days, min_size_mb=min_size_mb,
                include_archives=include_archives, scan_folders=scan_folders,
                progress_cb=lambda p: self._emit("scan_progress", p),
                include_media=include_media,
            )
            self._emit("scan_done", res)
        threading.Thread(target=worker, daemon=True).start()
        return {"ok": True}

    def compress_cold_items(self, items: list[dict], level: int = 5, recycle_originals: bool = True, permanent_delete: bool = False, image_mode: str = "off", video_mode: str = "off") -> dict:
        if not items:
            return {"ok": False, "error": "No items selected"}
        if self._is_busy:
            return {"ok": False, "error": "Another task is already running"}
        self._is_busy = True
        self._cancel_requested = False
        t0 = time.perf_counter()
        orig_total = sum(i.get("size_bytes", 0) for i in items)
        self._emit("task_start", {"task": "optimize", "orig_bytes": orig_total, "level": level})
        try:
            def on_stats(st: dict):
                elapsed = max(0.01, time.perf_counter() - t0)
                proc = st.get("processed_bytes", 0)
                tot = st.get("orig_bytes", orig_total) or orig_total
                out_b = st.get("out_bytes", 0)
                sp = st.get("speed_bps", 0) or (proc / elapsed if proc > 0 else 0.0)
                eta = st.get("eta_sec", 0) or (((tot - proc) / sp) if (sp > 0 and tot > proc) else 0.0)
                ratio = round(out_b / proc * 100.0, 2) if proc > 0 and out_b > 0 else 0.0
                self._emit("task_progress", {
                    "task": "Optimize Compress",
                    "pct": st.get("pct", 5),
                    "msg": st.get("msg", "Compressing..."),
                    "elapsed": round(elapsed, 2),
                    "orig_bytes": tot,
                    "processed_bytes": proc,
                    "out_bytes": out_b,
                    "ratio_pct": ratio,
                    "speed_bps": sp,
                    "eta_sec": round(eta, 1),
                    "level": level,
                })
            res = LowStorageOrchestrator.execute_snowball_batch(
                items, level=level, recycle_original=recycle_originals, permanent_delete=permanent_delete,
                image_mode=image_mode, video_mode=video_mode,
                stats_cb=on_stats,
                cancel_check=lambda: self._cancel_requested,
                log_cb=lambda line: self._emit("log", {"line": line}),
            )
            elapsed = max(0.01, round(time.perf_counter() - t0, 2))
            results = res.get("results", [])
            ok_results = [r for r in results if r.get("ok")]
            skipped_results = [r for r in results if r.get("skipped")]
            failed_results = [r for r in results if not r.get("ok") and not r.get("skipped") and not r.get("cancelled")]
            blocked = res.get("blocked", [])
            done_orig = sum(r.get("orig_bytes", 0) for r in ok_results)
            done_comp = sum(r.get("comp_bytes", 0) for r in ok_results)
            ratio_pct = round(done_comp / done_orig * 100.0, 2) if done_orig > 0 and done_comp > 0 else 0.0
            avg_sp = (done_orig / elapsed) if done_orig > 0 else 0.0
            cancelled = bool(self._cancel_requested or any(r.get("cancelled") for r in results))
            summary_error = ""
            if cancelled:
                summary_error = "Cancelled"
            elif failed_results:
                summary_error = "; ".join(f"{os.path.basename(r['path'])}: {r.get('error', 'Failed')}" for r in failed_results[:3])
            elif skipped_results and not ok_results:
                summary_error = "; ".join(f"{os.path.basename(r['path'])}: {r.get('reason', 'Skipped')}" for r in skipped_results[:3])
            elif blocked and not ok_results:
                summary_error = "Insufficient free disk space for selected item(s)"
            self._emit("task_done", {
                "task": "optimize",
                "ok": bool(ok_results) and not cancelled,
                "cancelled": cancelled,
                "elapsed": elapsed,
                "orig_bytes": done_orig,
                "out_bytes": done_comp,
                "ratio_pct": ratio_pct,
                "savings_pct": round(100.0 - ratio_pct, 2) if ratio_pct > 0 else 0.0,
                "avg_speed_bps": avg_sp,
                "skipped_count": len(skipped_results),
                "failed_count": len(failed_results),
                "blocked_count": len(blocked),
                "error": summary_error,
            })
            res["summary_error"] = summary_error
            return res
        except Exception as e:
            self._emit("task_done", {"task": "optimize", "ok": False, "elapsed": round(time.perf_counter() - t0, 2), "error": str(e)})
            return {"ok": False, "error": str(e)}
        finally:
            self._is_busy = False

    def compress_cold_together(self, paths: list[str], output_archive: str = "", level: int = 5, recycle_originals: bool = True, permanent_delete: bool = False, image_mode: str = "off", video_mode: str = "off") -> dict:
        if not paths:
            return {"ok": False, "error": "No items selected"}
        if self._is_busy:
            return {"ok": False, "error": "Another task is already running"}
        if not output_archive:
            parent = os.path.dirname(os.path.abspath(paths[0]))
            output_archive = os.path.join(parent, f"prism_bundle_{time.strftime('%Y%m%d_%H%M%S')}.prism")
        self._is_busy = True
        self._cancel_requested = False
        t0 = time.perf_counter()
        orig_total = self._measure_total_bytes(paths)
        self._emit("task_start", {"task": "optimize_bundle", "orig_bytes": orig_total, "level": level})
        try:
            def on_stats(st: dict):
                elapsed = max(0.01, time.perf_counter() - t0)
                proc = st.get("processed_bytes", 0)
                tot = st.get("orig_bytes", orig_total) or orig_total
                out_b = st.get("out_bytes", 0)
                sp = st.get("speed_bps", 0) or (proc / elapsed if proc > 0 else 0.0)
                eta = st.get("eta_sec", 0) or (((tot - proc) / sp) if (sp > 0 and tot > proc) else 0.0)
                self._emit("task_progress", {
                    "task": "Optimize Bundle",
                    "pct": st.get("pct", 5),
                    "msg": st.get("msg", "Bundling..."),
                    "elapsed": round(elapsed, 2),
                    "orig_bytes": tot,
                    "processed_bytes": proc,
                    "out_bytes": out_b,
                    "ratio_pct": round(out_b / proc * 100.0, 2) if proc > 0 and out_b > 0 else 0.0,
                    "speed_bps": sp,
                    "eta_sec": round(eta, 1),
                    "level": level,
                })
            res = compress_together_and_reclaim(
                paths, output_archive, level=level,
                recycle_originals=recycle_originals, permanent_delete=permanent_delete,
                image_mode=image_mode, video_mode=video_mode,
                stats_cb=on_stats,
                cancel_check=lambda: self._cancel_requested,
                log_cb=lambda line: self._emit("log", {"line": line}),
            )
            elapsed = max(0.01, round(time.perf_counter() - t0, 2))
            ok = bool(res.get("ok", False)) and not self._cancel_requested
            in_b = res.get("orig_bytes", 0)
            out_b = res.get("comp_bytes", 0)
            ratio_pct = round(out_b / in_b * 100.0, 2) if in_b > 0 and out_b > 0 else 0.0
            self._emit("task_done", {
                "task": "optimize_bundle",
                "ok": ok,
                "cancelled": self._cancel_requested,
                "elapsed": elapsed,
                "orig_bytes": in_b,
                "out_bytes": out_b,
                "ratio_pct": ratio_pct,
                "savings_pct": round(100.0 - ratio_pct, 2) if ratio_pct > 0 else 0.0,
                "avg_speed_bps": (in_b / elapsed) if in_b > 0 else 0.0,
                "output_archive": res.get("archive", ""),
                "error": "Cancelled" if self._cancel_requested else res.get("reason", ""),
            })
            return res
        except Exception as e:
            self._emit("task_done", {"task": "optimize_bundle", "ok": False, "elapsed": round(time.perf_counter() - t0, 2), "error": str(e)})
            return {"ok": False, "error": str(e)}
        finally:
            self._is_busy = False

    def reencode_optimizer_items(
        self,
        paths: list[str],
        image_mode: str = "hybrid",
        video_mode: str = "visual_lossless",
        output_mode: str = "inplace",
        output_dir: str = "",
        write_manifest: bool = True,
    ) -> dict:
        if not paths:
            return {"ok": False, "error": "No items selected"}
        if self._is_busy:
            return {"ok": False, "error": "Another task is already running"}
        self._is_busy = True
        self._cancel_requested = False
        t0 = time.perf_counter()
        try:
            orig_bytes = self._measure_total_bytes(paths)
            self._emit("task_start", {"task": "opt_reencode", "orig_bytes": orig_bytes, "level": 0})
            self._emit("log", {"line": f"Optimizer re-encode started (images={image_mode}, videos={video_mode}, mode={output_mode})..."})
            def on_stats(st: dict):
                self._emit("task_progress", {
                    "task": st.get("task", "Optimizer Media Re-encode"),
                    "pct": st.get("pct", 0),
                    "msg": st.get("msg", "Re-encoding media..."),
                    "elapsed": st.get("elapsed", 0),
                    "orig_bytes": st.get("orig_bytes", orig_bytes),
                    "processed_bytes": st.get("processed_bytes", 0),
                    "out_bytes": st.get("out_bytes", 0),
                    "ratio_pct": st.get("ratio_pct", 0),
                    "speed_bps": st.get("speed_bps", 0),
                    "eta_sec": st.get("eta_sec", 0),
                })
            res = media_opt.reencode_standalone(
                paths,
                output_dir=output_dir,
                image_mode=image_mode,
                video_mode=video_mode,
                output_mode=output_mode,
                copy_non_media=False,
                write_manifest=write_manifest,
                stats_cb=on_stats,
                cancel_check=lambda: self._cancel_requested,
            )
            elapsed = max(0.01, round(time.perf_counter() - t0, 2))
            cancelled = bool(self._cancel_requested or res.get("cancelled"))
            if cancelled:
                self._emit("task_done", {"task": "opt_reencode", "ok": False, "cancelled": True, "elapsed": elapsed, "error": "Cancelled"})
                return {"ok": False, "cancelled": True, "elapsed": elapsed}
            in_b = res.get("orig_bytes", 0)
            out_b = res.get("new_bytes", 0)
            saved_b = max(0, in_b - out_b)
            ratio_pct = round(out_b / in_b * 100.0, 2) if in_b > 0 and out_b > 0 else 0.0
            total_proc = res.get("total_media_bytes", orig_bytes) or in_b
            avg_speed = (total_proc / elapsed) if elapsed > 0 else 0.0
            self._emit("log", {"line": f"Optimizer re-encoded {res.get('converted_count', 0)} file(s), saved {saved_b / 1048576.0:.2f} MB in {elapsed}s"})
            self._emit("task_done", {
                "task": "opt_reencode",
                "ok": True,
                "cancelled": False,
                "elapsed": elapsed,
                "orig_bytes": in_b,
                "out_bytes": out_b,
                "ratio_pct": ratio_pct,
                "savings_pct": round(100.0 - ratio_pct, 2) if ratio_pct > 0 else 0.0,
                "avg_speed_bps": avg_speed,
                "converted_count": res.get("converted_count", 0),
                "skipped_count": res.get("skipped_count", 0),
            })
            return {
                "ok": True,
                "converted_count": res.get("converted_count", 0),
                "skipped_count": res.get("skipped_count", 0),
                "orig_bytes": in_b,
                "new_bytes": out_b,
                "saved_bytes": saved_b,
                "elapsed": elapsed,
                "done_paths": paths,
            }
        except Exception as e:
            self._emit("task_done", {"task": "opt_reencode", "ok": False, "error": str(e), "elapsed": round(time.perf_counter() - t0, 2)})
            return {"ok": False, "error": str(e)}
        finally:
            self._is_busy = False

    def vault_list(self) -> list[dict]:
        return self._vault.list_items()

    def vault_add(self, paths: list[str], level: int = 5, recycle_originals: bool = True, permanent_delete: bool = False) -> dict:
        added = [
            self._vault.add_item(p, level=level, recycle_original=recycle_originals, permanent_delete=permanent_delete)
            for p in paths
        ]
        return {"ok": True, "added": added}

    def vault_open(self, item_id: str, launch: bool = True) -> dict:
        return self._vault.open_item(item_id, launch=launch)

    def vault_restore(self, item_id: str, overwrite: bool = False) -> dict:
        return self._vault.restore_item(item_id, overwrite=overwrite)

    def vault_remove(self, item_id: str) -> dict:
        return self._vault.remove_item(item_id, delete_archive=True)

    # ==================== BENCHMARKS ====================
    def get_benchmark_data(self) -> dict:
        candidates = [
            Path(sys.executable).parent / "prism_benchmark_results.json",
            Path(__file__).resolve().parent.parent / "prism_benchmark_results.json",
        ]
        meipass = getattr(sys, "_MEIPASS", "")
        if meipass:
            candidates.insert(1, Path(meipass) / "prism_benchmark_results.json")
        res_file = next((p for p in candidates if p.exists()), candidates[-1])
        if not res_file.exists():
            return {"ok": False, "data": []}
        try:
            with open(res_file, "r", encoding="utf-8") as f:
                raw = json.load(f)
            normalized = []
            for r in raw:
                p = r.get("prism") or {}
                z = r.get("7z") or r.get("lzma2") or {}
                normalized.append({
                    "target": r.get("target", "unknown"),
                    "is_directory": bool(r.get("is_directory", False)),
                    "orig_bytes": r.get("orig_bytes", 0),
                    "orig_mib": r.get("orig_mib", 0.0),
                    "prism": {
                        "size": p.get("size", 0),
                        "ratio_pct": p.get("ratio_pct", 0.0),
                        "enc_seconds": p.get("enc_seconds", 0.0),
                        "enc_mib_s": p.get("enc_mib_s", 0.0),
                        "dec_seconds": p.get("dec_seconds", 0.0),
                        "dec_mib_s": p.get("dec_mib_s", 0.0),
                        "peak_ram_bytes": p.get("peak_ram_bytes", 0),
                    },
                    "lzma2": {
                        "size": z.get("size", 0),
                        "ratio_pct": z.get("ratio_pct", 0.0),
                        "enc_seconds": z.get("enc_seconds", 0.0),
                        "enc_mib_s": z.get("enc_mib_s", 0.0),
                        "dec_seconds": z.get("dec_seconds", 0.0),
                        "dec_mib_s": z.get("dec_mib_s", 0.0),
                        "peak_ram_bytes": z.get("peak_ram_bytes", 0),
                    },
                })
            return {"ok": True, "data": normalized}
        except Exception as e:
            return {"ok": False, "data": [], "error": str(e)}

    def _load_custom_benchmarks(self) -> list[dict]:
        if self._custom_bench_file.exists():
            try:
                with open(self._custom_bench_file, "r", encoding="utf-8") as f:
                    data = json.load(f)
                    return data if isinstance(data, list) else []
            except Exception:
                pass
        return []

    def _save_custom_benchmarks(self, items: list[dict]):
        with open(self._custom_bench_file, "w", encoding="utf-8") as f:
            json.dump(items[:50], f, indent=2)

    def get_custom_benchmarks(self) -> list[dict]:
        return self._load_custom_benchmarks()

    def delete_custom_benchmark(self, bench_id: str) -> list[dict]:
        items = [x for x in self._load_custom_benchmarks() if x.get("id") != bench_id]
        self._save_custom_benchmarks(items)
        return items

    def clear_custom_benchmarks(self) -> list[dict]:
        self._save_custom_benchmarks([])
        return []

    def _run_custom_benchmark_sync(
        self,
        target_path: str,
        level: int = 5,
        compare_lzma2: bool = True,
        verify_sha256: bool = True,
        enable_ptns: bool = True,
    ) -> dict:
        ap = os.path.abspath(target_path)
        if not os.path.exists(ap):
            return {"ok": False, "error": f"Target not found: {ap}"}
        orig_bytes = self._measure_total_bytes([ap])
        if orig_bytes <= 0:
            return {"ok": False, "error": "Target is empty (0 bytes)"}

        tmp_dir = Path(tempfile.mkdtemp(prefix="prism_bench_"))
        try:
            exe = prism.find_prism_exe()
            tmp_prism = str(tmp_dir / "bench.prism")
            cmd = [exe, "c", ap, tmp_prism, "--level", str(int(level)), "-y", "--meta", "--progress"]
            if not enable_ptns:
                cmd.append("--no-ptns")

            t0 = time.perf_counter()
            proc = subprocess.Popen(
                cmd,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                encoding="utf-8",
                errors="replace",
                bufsize=1,
                creationflags=_NO_WINDOW | _NORMAL_PRIORITY,
            )
            self._active_proc = proc
            last_lines: list[str] = []
            max_pct = 55 if compare_lzma2 else 80
            bm_state = {"done": 0, "tot": orig_bytes, "comp": 0, "phase": "", "phase_t0": t0}
            try:
                assert proc.stdout is not None
                for raw in proc.stdout:
                    if self._cancel_requested:
                        proc.terminate()
                        return {"ok": False, "cancelled": True, "error": "Cancelled"}
                    line = raw.strip()
                    if line.startswith("[PROGRESS]"):
                        m = re.match(r"\[PROGRESS\]\s+(\d+)\s+([^\d\s]+(?:\s+[^\d\s]+)*)(?:\s+(\d+)\s+(\d+)(?:\s+(\d+))?)?$", line)
                        if not m:
                            m = re.match(r"\[PROGRESS\]\s+(\d+)\s+(.*?)(?:\s+(\d+)\s+(\d+)(?:\s+(\d+))?)?$", line)
                        if m:
                            p_val = int(m.group(1))
                            p_msg = (m.group(2) or "Compressing").strip()
                            now_b = time.perf_counter()
                            if p_msg != bm_state["phase"]:
                                prev_ph = bm_state["phase"]
                                bm_state["phase"] = p_msg
                                bm_state["phase_t0"] = now_b
                                if p_msg in ("Preconditioning", "Compressing") and prev_ph in ("", "Scanning/Packing", "Packing", "Preconditioning"):
                                    bm_state["done"] = 0
                            if m.group(3) is not None and m.group(4) is not None:
                                bm_state["done"] = int(m.group(3))
                                if int(m.group(4)) > 0:
                                    bm_state["tot"] = int(m.group(4))
                                if m.group(5) is not None:
                                    bm_state["comp"] = int(m.group(5))
                            el = max(0.01, now_b - t0)
                            ph_el = max(0.01, now_b - bm_state["phase_t0"])
                            p_done = bm_state["done"]
                            p_tot = bm_state["tot"] or orig_bytes
                            sp = (p_done / ph_el) if p_done > 0 else 0.0
                            eta = ((p_tot - p_done) / sp) if (sp > 0 and p_tot > p_done) else 0.0
                            disk_out = 0
                            if os.path.isfile(tmp_prism):
                                try:
                                    disk_out = os.path.getsize(tmp_prism)
                                except OSError:
                                    pass
                            p_out = max(disk_out, bm_state["comp"])
                            p_rat = round(max(0.01, p_out / p_done * 100.0), 2) if (p_done > 0 and p_out > 0) else 0.0
                            self._emit("task_progress", {
                                "task": "benchmark",
                                "pct": min(max_pct, max(1, int(p_val * max_pct / 100))),
                                "msg": f"PRISM {p_msg}...",
                                "elapsed": round(el, 2),
                                "orig_bytes": p_tot,
                                "processed_bytes": p_done,
                                "out_bytes": p_out,
                                "ratio_pct": p_rat,
                                "speed_bps": round(sp, 2),
                                "eta_sec": round(eta, 2),
                                "level": int(level),
                            })
                    elif line:
                        last_lines.append(line)
                        if len(last_lines) > 20:
                            last_lines.pop(0)
                rc = proc.wait()
            finally:
                if self._active_proc is proc:
                    self._active_proc = None

            if self._cancel_requested:
                return {"ok": False, "cancelled": True, "error": "Cancelled"}
            enc_sec = max(0.001, time.perf_counter() - t0)
            if rc != 0 or not os.path.isfile(tmp_prism):
                return {"ok": False, "error": "\n".join(last_lines[-6:]) or "PRISM compress failed"}
            prism_bytes = os.path.getsize(tmp_prism)

            self._emit("task_progress", {
                "task": "benchmark",
                "pct": max_pct + 5,
                "msg": "Verifying PRISM archive...",
                "elapsed": round(time.perf_counter() - t0, 2),
                "orig_bytes": orig_bytes,
                "processed_bytes": orig_bytes,
                "out_bytes": prism_bytes,
                "ratio_pct": round(max(0.01, prism_bytes / orig_bytes * 100.0), 2) if (orig_bytes > 0 and prism_bytes > 0) else 0.0,
                "speed_bps": round(orig_bytes / enc_sec, 2) if enc_sec > 0 else 0,
                "eta_sec": 0,
                "level": int(level),
            })
            v_cmd = [exe, "t", tmp_prism] + (["--sha256"] if verify_sha256 else [])
            t_v0 = time.perf_counter()
            v_proc = subprocess.Popen(v_cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding="utf-8", errors="replace", creationflags=_NO_WINDOW)
            self._active_proc = v_proc
            try:
                while v_proc.poll() is None:
                    if self._cancel_requested:
                        v_proc.terminate()
                        return {"ok": False, "cancelled": True, "error": "Cancelled"}
                    time.sleep(0.1)
                v_rc = v_proc.returncode
            finally:
                if self._active_proc is v_proc:
                    self._active_proc = None
            dec_sec = max(0.001, time.perf_counter() - t_v0)
            verified = (v_rc == 0)

            lzma2_bytes = 0
            lzma2_enc_sec = 0.0
            lzma2_ratio = 0.0
            lzma2_enc_mibs = 0.0
            if compare_lzma2:
                preset = 9 if level >= 8 else (1 if level <= 2 else 5)
                t_lz0 = time.perf_counter()
                comp = lzma.LZMACompressor(format=lzma.FORMAT_RAW, filters=[{"id": lzma.FILTER_LZMA2, "preset": preset}])
                lz_done = 0

                def _feed_lzma(fp):
                    nonlocal lzma2_bytes, lz_done
                    while True:
                        if self._cancel_requested:
                            return False
                        chunk = fp.read(1024 * 1024)
                        if not chunk:
                            return True
                        lzma2_bytes += len(comp.compress(chunk))
                        lz_done += len(chunk)
                        el_lz = round(time.perf_counter() - t_lz0, 2)
                        sp_lz = (lz_done / el_lz) if el_lz > 0 else 0.0
                        eta_lz = ((orig_bytes - lz_done) / sp_lz) if (sp_lz > 0 and orig_bytes > lz_done) else 0.0
                        self._emit("task_progress", {
                            "task": "benchmark",
                            "pct": min(98, 60 + int((lz_done / max(1, orig_bytes)) * 38)),
                            "msg": "Benchmarking Python LZMA2...",
                            "elapsed": round(time.perf_counter() - t0, 2),
                            "orig_bytes": orig_bytes,
                            "processed_bytes": lz_done,
                            "out_bytes": lzma2_bytes,
                            "ratio_pct": round(max(0.01, lzma2_bytes / lz_done * 100.0), 2) if (lz_done > 0 and lzma2_bytes > 0) else 0.0,
                            "speed_bps": round(sp_lz, 2),
                            "eta_sec": round(eta_lz, 2),
                            "level": int(level),
                        })

                if os.path.isfile(ap):
                    with open(ap, "rb") as f:
                        if not _feed_lzma(f):
                            return {"ok": False, "cancelled": True, "error": "Cancelled"}
                else:
                    tar_path = str(tmp_dir / "tmp.tar")
                    with tarfile.open(tar_path, "w") as tf:
                        tf.add(ap, arcname=os.path.basename(ap))
                    with open(tar_path, "rb") as f:
                        if not _feed_lzma(f):
                            return {"ok": False, "cancelled": True, "error": "Cancelled"}
                lzma2_bytes += len(comp.flush())
                lzma2_enc_sec = max(0.001, time.perf_counter() - t_lz0)
                lzma2_ratio = round(lzma2_bytes / orig_bytes * 100.0, 2)
                lzma2_enc_mibs = round((orig_bytes / 1048576.0) / lzma2_enc_sec, 2)

            prism_ratio = round(prism_bytes / orig_bytes * 100.0, 2)
            delta_pct = round(((prism_bytes - lzma2_bytes) / lzma2_bytes * 100.0), 2) if lzma2_bytes > 0 else 0.0
            rec = {
                "id": uuid.uuid4().hex[:10],
                "timestamp": time.strftime("%Y-%m-%d %H:%M:%S"),
                "target": os.path.basename(ap) or ap,
                "path": ap,
                "level": int(level),
                "orig_bytes": orig_bytes,
                "prism_bytes": prism_bytes,
                "prism_ratio": prism_ratio,
                "prism_enc_mibs": round((orig_bytes / 1048576.0) / enc_sec, 2),
                "prism_dec_mibs": round((orig_bytes / 1048576.0) / dec_sec, 2),
                "lzma2_bytes": lzma2_bytes,
                "lzma2_ratio": lzma2_ratio,
                "lzma2_enc_mibs": lzma2_enc_mibs,
                "delta_pct": delta_pct,
                "verified": verified,
            }
            items = self._load_custom_benchmarks()
            items.insert(0, rec)
            self._save_custom_benchmarks(items)
            return {"ok": True, "record": rec}
        finally:
            shutil.rmtree(tmp_dir, ignore_errors=True)

    def start_custom_benchmark(self, target_path: str, level: int = 5, compare_lzma2: bool = True, verify_sha256: bool = True, enable_ptns: bool = True) -> dict:
        if self._is_busy:
            return {"ok": False, "error": "Another operation is already running"}
        self._is_busy = True
        self._cancel_requested = False

        def worker():
            t0 = time.perf_counter()
            self._emit("task_start", {"task": "benchmark", "orig_bytes": 0, "level": level})
            try:
                res = self._run_custom_benchmark_sync(target_path, level=level, compare_lzma2=compare_lzma2, verify_sha256=verify_sha256, enable_ptns=enable_ptns)
                elapsed = round(time.perf_counter() - t0, 2)
                self._emit("bench_done", res)
                rec = res.get("record") or {}
                b_orig = int(rec.get("orig_bytes") or 0)
                b_out = int(rec.get("prism_bytes") or 0)
                b_rat = float(rec.get("prism_ratio") or 0.0)
                b_spd = float(rec.get("prism_enc_mibs") or 0.0) * 1048576.0
                self._emit("task_done", {
                    "task": "benchmark", "ok": res.get("ok", False), "elapsed": elapsed,
                    "orig_bytes": b_orig, "out_bytes": b_out, "ratio_pct": b_rat, "avg_speed_bps": b_spd,
                    "error": res.get("error", ""),
                })
            except Exception as e:
                self._emit("task_done", {"task": "benchmark", "ok": False, "elapsed": round(time.perf_counter() - t0, 2), "error": str(e)})
            finally:
                self._is_busy = False

        threading.Thread(target=worker, daemon=True).start()
        return {"ok": True}
