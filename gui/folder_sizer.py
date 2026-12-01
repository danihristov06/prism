"""Fast, cancellable, dual-mode folder size resolver (Everything + Native parallel scandir)."""

from concurrent.futures import ThreadPoolExecutor
import ctypes
from ctypes import wintypes
import os
import shutil
import struct
import subprocess
import threading
import time
from typing import Callable, Optional
try:
    import winreg
except ImportError:
    winreg = None

_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
_FILE_ATTRIBUTE_REPARSE_POINT = 0x400
_EVERYTHING_REQUEST_SIZE = 0x00000010
_WIN32_INIT_DONE = False


def _init_win32_api():
    """Configure explicit 64-bit argtypes/restype for Win32 IPC functions."""
    global _WIN32_INIT_DONE
    if _WIN32_INIT_DONE:
        return
    user32 = ctypes.windll.user32
    kernel32 = ctypes.windll.kernel32

    kernel32.GetModuleHandleW.argtypes = [wintypes.LPCWSTR]
    kernel32.GetModuleHandleW.restype = wintypes.HMODULE

    user32.FindWindowW.argtypes = [wintypes.LPCWSTR, wintypes.LPCWSTR]
    user32.FindWindowW.restype = wintypes.HWND

    user32.RegisterClassExW.argtypes = [ctypes.c_void_p]
    user32.RegisterClassExW.restype = wintypes.ATOM

    user32.UnregisterClassW.argtypes = [wintypes.LPCWSTR, wintypes.HINSTANCE]
    user32.UnregisterClassW.restype = wintypes.BOOL

    user32.CreateWindowExW.argtypes = [
        wintypes.DWORD, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD,
        ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
        wintypes.HWND, wintypes.HMENU, wintypes.HINSTANCE, wintypes.LPVOID,
    ]
    user32.CreateWindowExW.restype = wintypes.HWND

    user32.DestroyWindow.argtypes = [wintypes.HWND]
    user32.DestroyWindow.restype = wintypes.BOOL

    user32.DefWindowProcW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
    user32.DefWindowProcW.restype = ctypes.c_ssize_t

    user32.ChangeWindowMessageFilterEx.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.DWORD, ctypes.c_void_p]
    user32.ChangeWindowMessageFilterEx.restype = wintypes.BOOL

    user32.SendMessageTimeoutW.argtypes = [
        wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM,
        wintypes.UINT, wintypes.UINT, ctypes.POINTER(ctypes.c_size_t),
    ]
    user32.SendMessageTimeoutW.restype = ctypes.c_ssize_t

    user32.PeekMessageW.argtypes = [
        ctypes.POINTER(wintypes.MSG), wintypes.HWND, wintypes.UINT, wintypes.UINT, wintypes.UINT,
    ]
    user32.PeekMessageW.restype = wintypes.BOOL

    user32.TranslateMessage.argtypes = [ctypes.POINTER(wintypes.MSG)]
    user32.TranslateMessage.restype = wintypes.BOOL

    user32.DispatchMessageW.argtypes = [ctypes.POINTER(wintypes.MSG)]
    user32.DispatchMessageW.restype = ctypes.c_ssize_t

    _WIN32_INIT_DONE = True


class FolderSizer:
    """Resolves folder sizes via Everything (Native IPC, DLL, or es.exe) with Native parallel scandir fallback."""

    def __init__(self, cache_ttl_sec: float = 60.0, max_workers: Optional[int] = None):
        self._cache_ttl = cache_ttl_sec
        self._max_workers = max_workers or min(8, os.cpu_count() or 4)
        self._cache_lock = threading.Lock()
        self._cache: dict[tuple[str, int], tuple[float, int, str]] = {}
        self._req_lock = threading.Lock()
        self._active_request_id = 0
        self._active_cancel: Optional[threading.Event] = None
        self._dll_lock = threading.Lock()
        self._dll_cache: dict[str, object] = {}
        self._ipc_lock = threading.Lock()
        self._ipc_fail_until = 0.0
        self._cached_candidate_dirs: Optional[list[str]] = None

    @staticmethod
    def _norm_path(path: str) -> str:
        return os.path.normcase(os.path.abspath(path))

    @staticmethod
    def _dir_mtime_ns(path: str) -> int:
        try:
            return os.stat(path, follow_symlinks=False).st_mtime_ns
        except OSError:
            return 0

    def get_cached_size(self, path: str) -> Optional[tuple[int, str]]:
        norm = self._norm_path(path)
        mtime_ns = self._dir_mtime_ns(path)
        key = (norm, mtime_ns)
        now = time.monotonic()
        with self._cache_lock:
            entry = self._cache.get(key)
            if entry and (now - entry[0]) <= self._cache_ttl:
                return entry[1], entry[2]
            if entry:
                self._cache.pop(key, None)
        return None

    def _put_cache(self, path: str, size: int, source: str):
        norm = self._norm_path(path)
        mtime_ns = self._dir_mtime_ns(path)
        key = (norm, mtime_ns)
        with self._cache_lock:
            if len(self._cache) > 4096:
                self._cache.clear()
            self._cache[key] = (time.monotonic(), size, source)

    @staticmethod
    def _extract_dir_from_reg_value(raw: object) -> Optional[str]:
        if not isinstance(raw, str):
            return None
        val = raw.strip()
        if not val:
            return None
        if val.startswith('"'):
            end_q = val.find('"', 1)
            if end_q > 1:
                val = val[1:end_q]
        else:
            for ext in (".exe", ".dll"):
                idx = val.lower().find(ext)
                if idx != -1:
                    val = val[: idx + len(ext)]
                    break
        val = val.strip().strip('"')
        if not val:
            return None
        if os.path.isdir(val):
            return val
        if os.path.isfile(val):
            return os.path.dirname(val)
        return None

    @classmethod
    def _registry_everything_dirs(cls) -> list[str]:
        if winreg is None:
            return []
        keys = (
            (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\voidtools\Everything"),
            (winreg.HKEY_CURRENT_USER, r"SOFTWARE\voidtools\Everything"),
            (winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Everything"),
        )
        views = (
            winreg.KEY_READ,
            winreg.KEY_READ | getattr(winreg, "KEY_WOW64_64KEY", 0),
            winreg.KEY_READ | getattr(winreg, "KEY_WOW64_32KEY", 0),
        )
        value_names = ("InstallLocation", "Path", "ExePath", "DisplayIcon", "UninstallString", "")
        dirs: list[str] = []
        seen: set[str] = set()
        for root, subkey in keys:
            for access in views:
                try:
                    with winreg.OpenKey(root, subkey, 0, access) as key:
                        for vname in value_names:
                            try:
                                raw, _ = winreg.QueryValueEx(key, vname)
                            except OSError:
                                continue
                            d = cls._extract_dir_from_reg_value(raw)
                            if d:
                                norm = os.path.normcase(os.path.abspath(d))
                                if norm not in seen:
                                    seen.add(norm)
                                    dirs.append(d)
                except OSError:
                    continue
        return dirs

    def _everything_candidate_dirs(self) -> list[str]:
        if self._cached_candidate_dirs is not None:
            return self._cached_candidate_dirs
        raw_dirs = [
            r"C:\Program Files\Everything",
            r"C:\Program Files (x86)\Everything",
            os.path.join(os.environ.get("LOCALAPPDATA", ""), "Everything") if os.environ.get("LOCALAPPDATA") else "",
            *self._registry_everything_dirs(),
        ]
        out: list[str] = []
        seen: set[str] = set()
        for d in raw_dirs:
            if not d:
                continue
            norm = os.path.normcase(os.path.abspath(d))
            if norm not in seen:
                seen.add(norm)
                out.append(d)
        self._cached_candidate_dirs = out
        return out

    def _find_everything_dll(self, custom_path: str = "") -> Optional[str]:
        candidates = []
        if custom_path:
            p = custom_path.strip().strip('"')
            if os.path.isdir(p):
                candidates.extend([os.path.join(p, "Everything64.dll"), os.path.join(p, "Everything32.dll")])
            elif p.lower().endswith(".dll") and os.path.isfile(p):
                candidates.append(p)
        for base in self._everything_candidate_dirs():
            candidates.append(os.path.join(base, "Everything64.dll"))
            candidates.append(os.path.join(base, "Everything32.dll"))
        for c in candidates:
            if c and os.path.isfile(c):
                return c
        return None

    def _find_everything_es(self, custom_path: str = "") -> Optional[str]:
        candidates = []
        if custom_path:
            p = custom_path.strip().strip('"')
            if os.path.isdir(p):
                candidates.append(os.path.join(p, "es.exe"))
            elif p.lower().endswith("es.exe") and os.path.isfile(p):
                candidates.append(p)
        which_es = shutil.which("es")
        if which_es:
            candidates.append(which_es)
        for base in self._everything_candidate_dirs():
            candidates.append(os.path.join(base, "es.exe"))
        for c in candidates:
            if c and os.path.isfile(c):
                return c
        return None

    def _find_everything_exe(self, custom_path: str = "") -> Optional[str]:
        candidates = []
        if custom_path:
            p = custom_path.strip().strip('"')
            if os.path.isdir(p):
                candidates.append(os.path.join(p, "Everything.exe"))
            elif p.lower().endswith("everything.exe") and os.path.isfile(p):
                candidates.append(p)
        which_exe = shutil.which("Everything.exe") or shutil.which("Everything")
        if which_exe:
            candidates.append(which_exe)
        for base in self._everything_candidate_dirs():
            candidates.append(os.path.join(base, "Everything.exe"))
        for c in candidates:
            if c and os.path.isfile(c):
                return c
        return None

    @staticmethod
    def _is_everything_exe_running() -> bool:
        try:
            res = subprocess.run(
                ["tasklist", "/FI", "IMAGENAME eq Everything.exe", "/NH"],
                capture_output=True, text=True, timeout=1.2, creationflags=_NO_WINDOW
            )
            return res.returncode == 0 and "everything.exe" in res.stdout.lower()
        except Exception:
            return False

    @staticmethod
    def _find_everything_ipc_hwnd() -> int:
        try:
            _init_win32_api()
            u32 = ctypes.windll.user32
            for cls in ("EVERYTHING_TASKBAR_NOTIFICATION", "EVERYTHING_TASKBAR_NOTIFICATION_(1.5a)"):
                h = u32.FindWindowW(cls, None)
                if h:
                    return int(h)
        except Exception:
            pass
        return 0

    def _query_everything_ipc_raw(
        self, query_str: str, max_results: int = 2000, hwnd_override: int = 0
    ) -> Optional[tuple[list[tuple[str, int]], bool]]:
        """Query Everything via Win32 WM_COPYDATA (QUERY2W). Returns ([(path, size), ...], saw_unindexed) or None."""
        if not hwnd_override and time.monotonic() < self._ipc_fail_until:
            return None
        hwnd_ev = hwnd_override or self._find_everything_ipc_hwnd()
        if not hwnd_ev:
            return None
        with self._ipc_lock:
            try:
                _init_win32_api()
                user32 = ctypes.windll.user32
                kernel32 = ctypes.windll.kernel32
                WM_COPYDATA = 0x004A
                HWND_MESSAGE = wintypes.HWND(-3)

                class COPYDATASTRUCT(ctypes.Structure):
                    _fields_ = [("dwData", ctypes.c_size_t), ("cbData", wintypes.DWORD), ("lpData", ctypes.c_void_p)]

                WNDPROC = ctypes.WINFUNCTYPE(ctypes.c_ssize_t, wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)

                class WNDCLASSEXW(ctypes.Structure):
                    _fields_ = [
                        ("cbSize", wintypes.UINT), ("style", wintypes.UINT), ("lpfnWndProc", WNDPROC),
                        ("cbClsExtra", ctypes.c_int), ("cbWndExtra", ctypes.c_int), ("hInstance", wintypes.HINSTANCE),
                        ("hIcon", wintypes.HICON), ("hCursor", wintypes.HICON), ("hbrBackground", wintypes.HBRUSH),
                        ("lpszMenuName", wintypes.LPCWSTR), ("lpszClassName", wintypes.LPCWSTR), ("hIconSm", wintypes.HICON),
                    ]

                reply_chunks: list[bytes] = []

                def wndproc(hwnd, msg, wparam, lparam):
                    if msg == WM_COPYDATA and lparam:
                        cds = ctypes.cast(lparam, ctypes.POINTER(COPYDATASTRUCT)).contents
                        if cds.lpData and cds.cbData > 0:
                            reply_chunks.append(ctypes.string_at(cds.lpData, cds.cbData))
                        return 1
                    return user32.DefWindowProcW(hwnd, msg, wparam, lparam)

                wp = WNDPROC(wndproc)
                hinst = kernel32.GetModuleHandleW(None)
                cls_name = f"PRISM_EV_IPC_{os.getpid()}_{threading.get_ident()}"
                wc = WNDCLASSEXW()
                wc.cbSize = ctypes.sizeof(WNDCLASSEXW)
                wc.lpfnWndProc = wp
                wc.hInstance = hinst
                wc.lpszClassName = cls_name
                if not user32.RegisterClassExW(ctypes.byref(wc)):
                    return None
                hwnd_reply = user32.CreateWindowExW(0, cls_name, "", 0, 0, 0, 0, 0, HWND_MESSAGE, None, hinst, None)
                if not hwnd_reply:
                    user32.UnregisterClassW(cls_name, hinst)
                    return None
                try:
                    try:
                        user32.ChangeWindowMessageFilterEx(hwnd_reply, WM_COPYDATA, 1, None)
                    except Exception:
                        pass
                    q_utf16 = (query_str + "\0").encode("utf-16-le")
                    hdr = struct.pack("<7I", int(hwnd_reply) & 0xFFFFFFFF, 1, 0, 0, max_results, 0x04 | 0x10, 1)
                    payload = hdr + q_utf16
                    buf = ctypes.create_string_buffer(payload)
                    cds = COPYDATASTRUCT(18, len(payload), ctypes.addressof(buf))
                    res_dw = ctypes.c_size_t(0)
                    ok = user32.SendMessageTimeoutW(
                        hwnd_ev, WM_COPYDATA, hwnd_reply, ctypes.addressof(cds), 0x0002, 500, ctypes.byref(res_dw)
                    )
                    if not ok or res_dw.value == 0:
                        if not hwnd_override:
                            self._ipc_fail_until = time.monotonic() + 5.0
                        return None
                    if not reply_chunks:
                        msg = wintypes.MSG()
                        deadline = time.monotonic() + 0.15
                        while not reply_chunks and time.monotonic() < deadline:
                            while user32.PeekMessageW(ctypes.byref(msg), hwnd_reply, 0, 0, 1):
                                user32.TranslateMessage(ctypes.byref(msg))
                                user32.DispatchMessageW(ctypes.byref(msg))
                            if not reply_chunks:
                                time.sleep(0.001)
                    if not reply_chunks:
                        if not hwnd_override:
                            self._ipc_fail_until = time.monotonic() + 5.0
                        return None
                    b = reply_chunks[0]
                    if len(b) < 20:
                        return None
                    _tot_items, num_items, _off, resp_flags, _sort = struct.unpack_from("<5I", b, 0)
                    results: list[tuple[str, int]] = []
                    saw_unindexed = False
                    for i in range(num_items):
                        item_off = 20 + i * 8
                        if item_off + 8 > len(b):
                            break
                        _flags, doff = struct.unpack_from("<2I", b, item_off)
                        p = doff
                        full_path = ""
                        for str_flag in (0x01, 0x02, 0x04, 0x08):
                            if resp_flags & str_flag:
                                if p + 4 > len(b):
                                    p = len(b) + 1
                                    break
                                slen = struct.unpack_from("<I", b, p)[0]
                                str_end = p + 4 + slen * 2
                                next_p = p + 4 + (slen + 1) * 2
                                if next_p > len(b):
                                    p = len(b) + 1
                                    break
                                if str_flag == 0x04:
                                    full_path = b[p + 4:str_end].decode("utf-16-le", errors="replace")
                                p = next_p
                        sz = -1
                        if (resp_flags & 0x10) and p + 8 <= len(b):
                            sz = struct.unpack_from("<q", b, p)[0]
                        if full_path:
                            if sz >= 0:
                                results.append((full_path, int(sz)))
                            else:
                                saw_unindexed = True
                    return results, saw_unindexed
                finally:
                    user32.DestroyWindow(hwnd_reply)
                    user32.UnregisterClassW(cls_name, hinst)
            except Exception:
                if not hwnd_override:
                    self._ipc_fail_until = time.monotonic() + 5.0
                return None

    def _query_everything_ipc(self, query_str: str, max_results: int = 2000, hwnd_override: int = 0) -> Optional[list[tuple[str, int]]]:
        raw = self._query_everything_ipc_raw(query_str, max_results=max_results, hwnd_override=hwnd_override)
        return raw[0] if raw is not None else None

    def _query_everything_ipc_parent(self, parent_dir: str, hwnd_override: int = 0) -> dict[str, int]:
        norm = os.path.abspath(parent_dir).rstrip("\\/")
        if len(norm) == 2 and norm[1] == ":":
            norm += "\\"
        rows = self._query_everything_ipc(f'folder: parent:"{norm}"', max_results=2000, hwnd_override=hwnd_override)
        if not rows:
            return {}
        return {self._norm_path(p): sz for p, sz in rows}

    def query_parent_instant(self, parent_dir: str, mode: str = "auto", hwnd_override: int = 0) -> dict[str, int]:
        """Synchronously resolve all direct child folder sizes via a single ~1-3ms Everything IPC query."""
        if mode not in ("auto", "everything"):
            return {}
        norm = os.path.abspath(parent_dir).rstrip("\\/")
        if len(norm) == 2 and norm[1] == ":":
            norm += "\\"
        rows = self._query_everything_ipc(f'folder: parent:"{norm}"', max_results=2000, hwnd_override=hwnd_override)
        if not rows:
            return {}
        out: dict[str, int] = {}
        for p, sz in rows:
            self._put_cache(p, sz, "everything")
            out[self._norm_path(p)] = sz
        return out

    def _query_everything_ipc_one(self, path: str, hwnd_override: int = 0) -> Optional[int]:
        norm = os.path.abspath(path).rstrip("\\/")
        if len(norm) == 2 and norm[1] == ":":
            norm += "\\"
        rows = self._query_everything_ipc(f'folder: exact:"{norm}"', max_results=5, hwnd_override=hwnd_override)
        if not rows:
            return None
        target_norm = self._norm_path(path)
        for p, sz in rows:
            if self._norm_path(p) == target_norm:
                return sz
        return rows[0][1]

    def get_everything_status(self, custom_path: str = "") -> dict:
        if self._find_everything_ipc_hwnd():
            t0 = time.perf_counter()
            raw = self._query_everything_ipc_raw('folder: parent:"C:\\\\"', max_results=5)
            lat_ms = round((time.perf_counter() - t0) * 1000.0, 2)
            if raw is not None:
                rows, saw_unindexed = raw
                indexed = True if rows else (not saw_unindexed)
                return {
                    "available": True,
                    "method": "ipc",
                    "path": "Everything Native IPC",
                    "running": True,
                    "exe_found": True,
                    "ipc_ok": True,
                    "latency_ms": lat_ms,
                    "folder_sizes_indexed": indexed,
                }
            return {
                "available": True,
                "method": "ipc",
                "path": "Everything Native IPC",
                "running": True,
                "exe_found": True,
                "ipc_ok": False,
                "latency_ms": 0.0,
                "folder_sizes_indexed": False,
            }
        exe_found = bool(self._find_everything_exe(custom_path) or self._is_everything_exe_running())
        dll_path = self._find_everything_dll(custom_path)
        if dll_path:
            running = self._probe_dll_running(dll_path)
            return {"available": True, "method": "dll", "path": dll_path, "running": running, "exe_found": exe_found}
        es_path = self._find_everything_es(custom_path)
        if es_path:
            running = self._probe_es_running(es_path)
            return {"available": True, "method": "es", "path": es_path, "running": running, "exe_found": exe_found}
        return {"available": False, "method": "none", "path": "", "running": False, "exe_found": exe_found}

    def _load_dll(self, dll_path: str):
        with self._dll_lock:
            if dll_path in self._dll_cache:
                return self._dll_cache[dll_path]
            dll = ctypes.WinDLL(dll_path)
            dll.Everything_SetSearchW.argtypes = [ctypes.c_wchar_p]
            dll.Everything_SetRequestFlags.argtypes = [ctypes.c_uint32]
            dll.Everything_QueryW.argtypes = [ctypes.c_bool]
            dll.Everything_QueryW.restype = ctypes.c_bool
            dll.Everything_GetNumResults.restype = ctypes.c_uint32
            dll.Everything_GetLastError.restype = ctypes.c_uint32
            dll.Everything_GetResultSize.argtypes = [ctypes.c_uint32, ctypes.POINTER(ctypes.c_int64)]
            dll.Everything_GetResultSize.restype = ctypes.c_bool
            self._dll_cache[dll_path] = dll
            return dll

    def _probe_dll_running(self, dll_path: str) -> bool:
        try:
            with self._dll_lock:
                dll = self._load_dll(dll_path)
                dll.Everything_SetSearchW("exact:C:\\Windows")
                dll.Everything_SetRequestFlags(_EVERYTHING_REQUEST_SIZE)
                ok = dll.Everything_QueryW(True)
                err = dll.Everything_GetLastError()
                return bool(ok and err == 0)
        except Exception:
            return False

    def _probe_es_running(self, es_path: str) -> bool:
        try:
            res = subprocess.run(
                [es_path, "-n", "1", "C:\\Windows"],
                capture_output=True, text=True, timeout=1.2, creationflags=_NO_WINDOW
            )
            return res.returncode == 0
        except Exception:
            return False

    def _query_everything_dll(self, path: str, dll_path: str) -> Optional[int]:
        try:
            norm = os.path.abspath(path).rstrip("\\/")
            if len(norm) == 2 and norm[1] == ":":
                norm += "\\"
            with self._dll_lock:
                dll = self._load_dll(dll_path)
                dll.Everything_SetSearchW(f'exact:"{norm}"')
                dll.Everything_SetRequestFlags(_EVERYTHING_REQUEST_SIZE)
                if not dll.Everything_QueryW(True):
                    return None
                if dll.Everything_GetLastError() != 0:
                    return None
                if dll.Everything_GetNumResults() < 1:
                    return None
                sz = ctypes.c_int64(-1)
                if dll.Everything_GetResultSize(0, ctypes.byref(sz)) and sz.value >= 0:
                    return int(sz.value)
        except Exception:
            pass
        return None

    def _query_everything_es(self, path: str, es_path: str) -> Optional[int]:
        try:
            norm = os.path.abspath(path).rstrip("\\/")
            res = subprocess.run(
                [es_path, "-get-size", "-exact", norm],
                capture_output=True, text=True, timeout=1.5, creationflags=_NO_WINDOW
            )
            if res.returncode != 0:
                return None
            for line in res.stdout.splitlines():
                s = line.strip()
                if s.isdigit():
                    val = int(s)
                    return val if val >= 0 else None
        except Exception:
            pass
        return None

    def _query_everything(self, path: str, custom_path: str = "") -> Optional[int]:
        ipc_val = self._query_everything_ipc_one(path)
        if ipc_val is not None:
            return ipc_val
        dll_path = self._find_everything_dll(custom_path)
        if dll_path:
            val = self._query_everything_dll(path, dll_path)
            if val is not None:
                return val
        es_path = self._find_everything_es(custom_path)
        if es_path:
            return self._query_everything_es(path, es_path)
        return None

    @staticmethod
    def _walk_size_native(root_path: str, cancel_event: Optional[threading.Event] = None) -> Optional[int]:
        total = 0
        stack = [root_path]
        steps = 0
        while stack:
            if cancel_event and cancel_event.is_set():
                return None
            cur = stack.pop()
            try:
                with os.scandir(cur) as it:
                    for entry in it:
                        steps += 1
                        if cancel_event and (steps & 255) == 0 and cancel_event.is_set():
                            return None
                        try:
                            if entry.is_symlink():
                                continue
                            st = entry.stat(follow_symlinks=False)
                            attrs = getattr(st, "st_file_attributes", 0)
                            if attrs & _FILE_ATTRIBUTE_REPARSE_POINT:
                                continue
                            if entry.is_dir(follow_symlinks=False):
                                stack.append(entry.path)
                            else:
                                total += st.st_size
                        except OSError:
                            continue
            except OSError:
                continue
        return total

    def resolve_one(self, path: str, mode: str = "auto", custom_es_path: str = "", cancel_event: Optional[threading.Event] = None) -> Optional[tuple[int, str]]:
        if mode == "off":
            return None
        cached = self.get_cached_size(path)
        if cached is not None:
            return cached
        if mode in ("auto", "everything"):
            ev_size = self._query_everything(path, custom_es_path)
            if ev_size is not None:
                self._put_cache(path, ev_size, "everything")
                return ev_size, "everything"
            if mode == "everything":
                return None
        if cancel_event and cancel_event.is_set():
            return None
        nat_size = self._walk_size_native(path, cancel_event=cancel_event)
        if nat_size is not None:
            self._put_cache(path, nat_size, "native")
            return nat_size, "native"
        return None

    def cancel_active(self):
        with self._req_lock:
            if self._active_cancel is not None:
                self._active_cancel.set()

    def resolve_batch(
        self,
        request_id: int,
        paths: list[str],
        mode: str = "auto",
        custom_es_path: str = "",
        on_size: Optional[Callable[[dict], None]] = None,
        on_done: Optional[Callable[[dict], None]] = None,
    ):
        with self._req_lock:
            if self._active_cancel is not None:
                self._active_cancel.set()
            self._active_request_id = request_id
            cancel_ev = threading.Event()
            self._active_cancel = cancel_ev

        def worker():
            try:
                if mode == "off" or not paths:
                    if on_done:
                        on_done({"request_id": request_id})
                    return
                remaining = []
                for p in paths:
                    cached = self.get_cached_size(p)
                    if cached is not None:
                        if on_size and not cancel_ev.is_set():
                            on_size({"request_id": request_id, "path": p, "size": cached[0], "source": cached[1]})
                    else:
                        remaining.append(p)
                if remaining and mode in ("auto", "everything") and self._find_everything_ipc_hwnd():
                    by_parent: dict[str, list[str]] = {}
                    for p in remaining:
                        by_parent.setdefault(os.path.dirname(os.path.abspath(p)), []).append(p)
                    missed = []
                    for parent_dir, group in by_parent.items():
                        if cancel_ev.is_set():
                            return
                        ev_map = self._query_everything_ipc_parent(parent_dir)
                        for p in group:
                            sz = ev_map.get(self._norm_path(p))
                            if sz is not None:
                                self._put_cache(p, sz, "everything")
                                if on_size and not cancel_ev.is_set():
                                    on_size({"request_id": request_id, "path": p, "size": sz, "source": "everything"})
                            else:
                                missed.append(p)
                    remaining = missed
                if not remaining or mode == "everything":
                    return
                fallback_mode = "native" if mode == "auto" else mode
                with ThreadPoolExecutor(max_workers=self._max_workers) as pool:
                    futures = {
                        pool.submit(self.resolve_one, p, fallback_mode, custom_es_path, cancel_ev): p
                        for p in remaining
                    }
                    for fut, p in futures.items():
                        if cancel_ev.is_set():
                            break
                        try:
                            res = fut.result()
                            if res is not None and not cancel_ev.is_set() and on_size:
                                sz, src = res
                                on_size({"request_id": request_id, "path": p, "size": sz, "source": src})
                        except Exception:
                            continue
            finally:
                if not cancel_ev.is_set() and on_done:
                    on_done({"request_id": request_id})

        threading.Thread(target=worker, daemon=True).start()

    def quick_path_info(self, paths: list[str], mode: str = "auto", custom_es_path: str = "") -> list[dict]:
        out = []
        for p in paths:
            ap = os.path.abspath(p)
            name = os.path.basename(ap) or ap
            if os.path.isdir(ap):
                res = self.resolve_one(ap, mode=mode if mode != "off" else "native", custom_es_path=custom_es_path)
                sz = res[0] if res else 0
                out.append({"path": ap, "name": name, "is_dir": True, "size": sz})
            elif os.path.isfile(ap):
                try:
                    sz = os.path.getsize(ap)
                except OSError:
                    sz = 0
                out.append({"path": ap, "name": name, "is_dir": False, "size": sz})
        return out
