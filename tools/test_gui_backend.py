#!/usr/bin/env python3
"""Automated end-to-end tests for PRISM Studio backend, scanner, vault, and UI assets."""

import os
import shutil
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, ROOT)

from gui.backend import PrismStudioAPI
from gui.scanner import ColdFileScanner, DirectUseVault, DiskSpaceGuard, LowStorageOrchestrator, probe_archive_recompress


def main():
    with tempfile.TemporaryDirectory() as tmp:
        api = PrismStudioAPI(vault_dir=os.path.join(tmp, "api_vault"), settings_file=os.path.join(tmp, "settings.json"))
        # 1. Create test files (old compressible + recent)
        old_file = os.path.join(tmp, "old_log.txt")
        with open(old_file, "wb") as f:
            f.write(b"PRISM Studio cold file test line 1234567890\n" * 5000)
        old_ts = time.time() - (120 * 86400)
        os.utime(old_file, (old_ts, old_ts))

        # 2. Test ColdFileScanner
        scanner = ColdFileScanner()
        scan_res = scanner.scan([tmp], min_age_days=90, min_size_mb=0.05)
        assert scan_res["total_candidates"] >= 1, f"Expected >=1 cold candidate, got {scan_res}"
        assert scan_res["candidates"][0]["est_savings_pct"] > 50.0

        # 3. Test DirectUseVault (add -> list -> open directly -> restore -> remove)
        vault_dir = os.path.join(tmp, "vault")
        vault = DirectUseVault(vault_dir=vault_dir)
        entry = vault.add_item(old_file, level=5, recycle_original=False)
        assert entry["comp_bytes"] < entry["orig_bytes"]
        assert len(vault.list_items()) == 1
        opened = vault.open_item(entry["id"], launch=False)
        assert os.path.exists(opened["opened_path"])
        restored_path = os.path.join(tmp, "restored_old_log.txt")
        vault.restore_item(entry["id"], dest_path=restored_path, overwrite=True)
        assert open(restored_path, "rb").read() == open(old_file, "rb").read()
        vault.remove_item(entry["id"], delete_archive=True)
        assert len(vault.list_items()) == 0

        # 4. Test PrismStudioAPI archive open, folder list, search, direct open, and conflict check
        arc = os.path.join(tmp, "test.prism")
        import prism
        prism.compress(old_file, arc, level=5, overwrite=True, embed_meta=True)
        assert api.check_conflicts([arc])["has_conflicts"] is True
        o_res = api.open_archive(arc)
        assert o_res["ok"] is True
        lst = api.list_folder("", "", 0, 50)
        assert lst["total"] >= 1
        d_res = api.open_entry_direct(arc, lst["items"][0]["path"], launch=False)
        assert d_res["ok"] is True and os.path.exists(d_res["path"])

        # 4b. Test real extraction conflict detection (empty dir = False, existing file = True)
        empty_ext = os.path.join(tmp, "empty_ext")
        os.makedirs(empty_ext, exist_ok=True)
        assert api.check_extract_conflicts(arc, empty_ext)["has_conflicts"] is False
        shutil.copy2(old_file, os.path.join(empty_ext, lst["items"][0]["path"]))
        c_res = api.check_extract_conflicts(arc, empty_ext)
        assert c_res["has_conflicts"] is True and c_res["total_conflicts"] == 1

        # 4c. Test local filesystem browser
        drives_res = api.fs_list("")
        assert len(drives_res["items"]) >= 1
        dir_res = api.fs_list(tmp)
        assert any(it["is_prism"] for it in dir_res["items"])

        # 5. Test probe_archive_recompress (compressible .zip vs incompressible .zip)
        import random, zipfile
        rng = random.Random(42)
        words = [b"prism", b"archive", b"compression", b"parallel", b"throughput", b"benchmark", b"engine", b"bwt"]
        comp_zip = os.path.join(tmp, "compressible.zip")
        with zipfile.ZipFile(comp_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
            for k in range(10):
                lines = [
                    f"2026-11-24T12:{i%60:02d}Z op={words[rng.randrange(len(words))].decode()} id={i%500}\n".encode("ascii")
                    for i in range(2500)
                ]
                zf.writestr(f"log_{k:02d}.txt", b"".join(lines))
        p_win = probe_archive_recompress(comp_zip, os.path.getsize(comp_zip))
        assert p_win is not None and p_win["est_savings_pct"] > 20.0, f"Expected >20% win, got {p_win}"

        incomp_zip = os.path.join(tmp, "incompressible.zip")
        with zipfile.ZipFile(incomp_zip, "w", compression=zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("rand.bin", os.urandom(200000))
        p_loss = probe_archive_recompress(incomp_zip, os.path.getsize(incomp_zip))
        assert p_loss is None, f"Expected None for incompressible zip, got {p_loss}"

        # 6. Test DiskSpaceGuard.plan_low_storage_batch on simulated 5 GB free
        GB = 1024 * 1024 * 1024
        sim_items = [
            {"path": "a.bin", "size_bytes": 4 * GB, "est_saved_bytes": 3 * GB},   # est_comp = 1 GB
            {"path": "b.bin", "size_bytes": 3 * GB, "est_saved_bytes": 2 * GB},   # est_comp = 1 GB
            {"path": "c.bin", "size_bytes": 6 * GB, "est_saved_bytes": 3 * GB},   # est_comp = 3 GB
        ]
        plan_no = DiskSpaceGuard.plan_low_storage_batch(sim_items, tmp, free_immediately=False, simulated_free_bytes=5 * GB)
        assert plan_no["low_storage_mode"] is True
        assert plan_no["can_fit_all"] is False and plan_no["needs_immediate_delete"] is True

        plan_yes = DiskSpaceGuard.plan_low_storage_batch(sim_items, tmp, free_immediately=True, simulated_free_bytes=5 * GB)
        assert plan_yes["can_fit_all"] is True and len(plan_yes["ordered_items"]) == 3

        too_big = [{"path": "huge.bin", "size_bytes": 8 * GB, "est_saved_bytes": 2 * GB}]  # est_comp = 6 GB > 5 GB
        plan_blk = DiskSpaceGuard.plan_low_storage_batch(too_big, tmp, free_immediately=True, simulated_free_bytes=5 * GB)
        assert plan_blk["can_fit_all"] is False and len(plan_blk["blocked_items"]) == 1

        # 7. Test Snowball Space Reclaimer (5 GB free + 8 GB item unlocked by smaller items!)
        snow_items = [
            {"path": "s1.bin", "size_bytes": 3 * GB, "est_saved_bytes": int(2.5 * GB)},  # comp=0.5 GB
            {"path": "s2.bin", "size_bytes": 4 * GB, "est_saved_bytes": 3 * GB},         # comp=1.0 GB
            {"path": "big8g.bin", "size_bytes": 8 * GB, "est_saved_bytes": int(3.2 * GB)},  # comp=4.8 GB (> 4.5 GB initially!)
        ]
        snow_plan = LowStorageOrchestrator.plan_snowball_batch(
            snow_items, tmp, free_immediately=True, simulated_free_bytes=5 * GB
        )
        assert snow_plan["can_fit_all"] is True, f"Expected snowball to unlock 8GB item: {snow_plan}"
        assert snow_plan["ordered_items"][0]["path"] == "s2.bin"
        assert "big8g.bin" in [x["path"] for x in snow_plan["ordered_items"][1:]]

        # 8. Test Wave-Draining Folder + Solid Consolidation
        w_dir = os.path.join(tmp, "wave_src")
        os.makedirs(w_dir, exist_ok=True)
        for wi in range(4):
            with open(os.path.join(w_dir, f"f_{wi}.txt"), "wb") as f:
                f.write((f"Wave test {wi} " * 5000).encode("ascii"))
        w_out = os.path.join(tmp, "wave_final.prism")
        w_res = LowStorageOrchestrator.wave_drain_folder(w_dir, w_out, level=5, wave_budget_bytes=120000)
        assert w_res["ok"] is True and w_res["waves"] >= 2 and os.path.exists(w_out)

        # 9. Test .7z stratified probe (if 7z is on PATH)
        import subprocess
        sz_exe = shutil.which("7z")
        if sz_exe:
            try:
                no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
                arc_7z_rand = os.path.join(tmp, "rand.7z")
                rand_bin = os.path.join(tmp, "rand.bin")
                with open(rand_bin, "wb") as f:
                    f.write(os.urandom(150000))
                subprocess.run([sz_exe, "a", "-mx=5", arc_7z_rand, rand_bin], check=True, capture_output=True, creationflags=no_win)
                assert probe_archive_recompress(arc_7z_rand, os.path.getsize(arc_7z_rand)) is None
            except OSError:
                pass  # WindowsApps store alias not accessible in sandbox

        # 10. Test compress_together_and_reclaim
        from gui.scanner import compress_together_and_reclaim
        t1 = os.path.join(tmp, "tog1.txt")
        t2 = os.path.join(tmp, "tog2.txt")
        with open(t1, "wb") as f:
            f.write(b"Together test 1\n" * 3000)
        with open(t2, "wb") as f:
            f.write(b"Together test 2\n" * 3000)
        tog_arc = os.path.join(tmp, "bundle.prism")
        tog_res = compress_together_and_reclaim([t1, t2], tog_arc, level=5, recycle_originals=False, permanent_delete=True)
        assert tog_res["ok"] is True and os.path.exists(tog_arc)
        assert not os.path.exists(t1) and not os.path.exists(t2)

        # 11. Test whole-drive hierarchy (skip Windows, don't collapse Downloads, find nested cold folders)
        drv = os.path.join(tmp, "sim_drive")
        os.makedirs(os.path.join(drv, "Windows"), exist_ok=True)
        with open(os.path.join(drv, "Windows", "old_sys.bin"), "wb") as f:
            f.write(b"sys " * 50000)
        os.utime(os.path.join(drv, "Windows", "old_sys.bin"), (old_ts, old_ts))

        dl_dir = os.path.join(drv, "Users", "alice", "Downloads")
        old_proj = os.path.join(dl_dir, "old_proj")
        os.makedirs(old_proj, exist_ok=True)
        with open(os.path.join(old_proj, "data.txt"), "wb") as f:
            f.write(b"Old project data line 12345\n" * 6000)
        os.utime(os.path.join(old_proj, "data.txt"), (old_ts, old_ts))
        with open(os.path.join(dl_dir, "recent.txt"), "wb") as f:
            f.write(b"recent")

        old_game = os.path.join(drv, "games", "old_game")
        os.makedirs(old_game, exist_ok=True)
        with open(os.path.join(old_game, "assets.txt"), "wb") as f:
            f.write(b"Game asset text line 98765\n" * 6000)
        os.utime(os.path.join(old_game, "assets.txt"), (old_ts, old_ts))

        # Arbitrary organizing tree: MyArchive/Year2023/{ClientA, ClientB} -> should descend to ClientA & ClientB
        for cli in ("ClientA", "ClientB"):
            cdir = os.path.join(drv, "MyArchive", "Year2023", cli)
            os.makedirs(cdir, exist_ok=True)
            with open(os.path.join(cdir, "report.txt"), "wb") as f:
                f.write((f"Client {cli} report data\n" * 6000).encode("ascii"))
            os.utime(os.path.join(cdir, "report.txt"), (old_ts, old_ts))

        # Atomic game/app unit: MyArchive/OldGames/SpaceGame with .exe + _Data + DLC -> kept as ONE unit
        sg = os.path.join(drv, "MyArchive", "OldGames", "SpaceGame")
        os.makedirs(os.path.join(sg, "SpaceGame_Data"), exist_ok=True)
        os.makedirs(os.path.join(sg, "DLC"), exist_ok=True)
        with open(os.path.join(sg, "SpaceGame.exe"), "wb") as f:
            f.write(b"MZ" + b"\x00" * 50000)
        os.utime(os.path.join(sg, "SpaceGame.exe"), (old_ts, old_ts))
        with open(os.path.join(sg, "SpaceGame_Data", "pack.dat"), "wb") as f:
            f.write(b"SpaceGame data asset\n" * 5000)
        os.utime(os.path.join(sg, "SpaceGame_Data", "pack.dat"), (old_ts, old_ts))
        with open(os.path.join(sg, "DLC", "dlc.dat"), "wb") as f:
            f.write(b"SpaceGame DLC asset\n" * 5000)
        os.utime(os.path.join(sg, "DLC", "dlc.dat"), (old_ts, old_ts))

        drv_res = scanner.scan([drv], min_age_days=30, min_size_mb=0.05, scan_folders=True)
        cand_names = {c["name"] for c in drv_res["candidates"]}
        assert "Windows" not in cand_names, f"Windows should be skipped: {cand_names}"
        assert "old_proj" in cand_names and "old_game" in cand_names, f"Expected old_proj & old_game, got {cand_names}"
        assert "ClientA" in cand_names and "ClientB" in cand_names, f"Expected ClientA & ClientB, got {cand_names}"
        assert "Year2023" not in cand_names and "MyArchive" not in cand_names, f"Should descend past organizing folders: {cand_names}"
        assert "SpaceGame" in cand_names and "DLC" not in cand_names and "SpaceGame_Data" not in cand_names, f"SpaceGame should stay atomic: {cand_names}"
        for c in drv_res["candidates"]:
            assert c["est_savings_pct"] > 20.0

        file_res = scanner.scan([drv], min_age_days=30, min_size_mb=0.05, scan_folders=False)
        file_names = {c["name"] for c in file_res["candidates"]}
        assert "data.txt" in file_names and "assets.txt" in file_names, f"Expected individual cold files: {file_names}"

        # 12. Test FolderSizer native fast mode, cache, and get_everything_status
        from gui.folder_sizer import FolderSizer, _init_win32_api
        fsz = FolderSizer()
        ev_stat = fsz.get_everything_status()
        assert "available" in ev_stat and "method" in ev_stat
        sz_res = fsz.resolve_one(sg, mode="native")
        assert sz_res is not None and sz_res[0] > 50000 and sz_res[1] == "native"
        assert fsz.get_cached_size(sg) is not None

        # 12b. Test Win32 WM_COPYDATA Everything IPC wire protocol (EVERYTHING_IPC_QUERY2W / LIST2) & inline fs_list
        import ctypes, struct, threading
        from ctypes import wintypes
        _init_win32_api()
        u32 = ctypes.windll.user32
        k32 = ctypes.windll.kernel32
        u32.SendMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
        u32.SendMessageW.restype = ctypes.c_ssize_t
        WM_COPYDATA = 0x004A
        mock_ready = threading.Event()
        mock_stop = threading.Event()
        mock_hwnd_holder = [0]
        mock_dir = os.path.join(tmp, "mock_ev_dir")
        os.makedirs(mock_dir, exist_ok=True)
        expected_sizes = {}
        for idx in range(50):
            sub_p = os.path.join(mock_dir, f"folder_{idx:02d}")
            os.makedirs(sub_p, exist_ok=True)
            expected_sizes[os.path.normcase(os.path.abspath(sub_p))] = (5_000_000_000 + idx * 12345) if idx == 0 else (1024 * (idx + 1))

        def mock_ev_thread():
            class CDS(ctypes.Structure):
                _fields_ = [("dwData", ctypes.c_size_t), ("cbData", wintypes.DWORD), ("lpData", ctypes.c_void_p)]
            WPROC = ctypes.WINFUNCTYPE(ctypes.c_ssize_t, wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
            class WCEX(ctypes.Structure):
                _fields_ = [
                    ("cbSize", wintypes.UINT), ("style", wintypes.UINT), ("lpfnWndProc", WPROC),
                    ("cbClsExtra", ctypes.c_int), ("cbWndExtra", ctypes.c_int), ("hInstance", wintypes.HINSTANCE),
                    ("hIcon", wintypes.HICON), ("hCursor", wintypes.HICON), ("hbrBackground", wintypes.HBRUSH),
                    ("lpszMenuName", wintypes.LPCWSTR), ("lpszClassName", wintypes.LPCWSTR), ("hIconSm", wintypes.HICON),
                ]
            def wp(hwnd, msg, wparam, lparam):
                if msg == WM_COPYDATA and lparam:
                    cds = ctypes.cast(lparam, ctypes.POINTER(CDS)).contents
                    if cds.dwData == 18 and cds.cbData >= 28:
                        raw = ctypes.string_at(cds.lpData, cds.cbData)
                        reply_hwnd, _max_res, _off, _flags, _qmax, req_flags, _sort = struct.unpack_from("<7I", raw, 0)
                        assert req_flags == (0x04 | 0x10), f"Unexpected req_flags: {req_flags:#x}"
                        entries = sorted(expected_sizes.items())
                        n = len(entries)
                        hdr_len = 20 + n * 8
                        items_tbl = bytearray()
                        data_blob = bytearray()
                        for p_str, sz_val in entries:
                            items_tbl += struct.pack("<2I", 0x02, hdr_len + len(data_blob))
                            p_u16 = p_str.encode("utf-16-le")
                            data_blob += struct.pack("<I", len(p_str)) + p_u16 + b"\x00\x00" + struct.pack("<q", sz_val)
                        resp_bytes = struct.pack("<5I", n, n, 0, req_flags, 1) + bytes(items_tbl) + bytes(data_blob)
                        rbuf = ctypes.create_string_buffer(resp_bytes)
                        rcds = CDS(0, len(resp_bytes), ctypes.addressof(rbuf))
                        u32.SendMessageW(wintypes.HWND(reply_hwnd), WM_COPYDATA, hwnd, ctypes.addressof(rcds))
                        return 1
                return u32.DefWindowProcW(hwnd, msg, wparam, lparam)
            wproc_cb = WPROC(wp)
            hinst = k32.GetModuleHandleW(None)
            cname = f"MOCK_EV_SRV_{os.getpid()}"
            wc = WCEX(cbSize=ctypes.sizeof(WCEX), lpfnWndProc=wproc_cb, hInstance=hinst, lpszClassName=cname)
            u32.RegisterClassExW(ctypes.byref(wc))
            h = u32.CreateWindowExW(0, cname, "", 0, 0, 0, 0, 0, wintypes.HWND(-3), None, hinst, None)
            mock_hwnd_holder[0] = int(h)
            mock_ready.set()
            m = wintypes.MSG()
            while not mock_stop.is_set():
                while u32.PeekMessageW(ctypes.byref(m), h, 0, 0, 1):
                    u32.TranslateMessage(ctypes.byref(m))
                    u32.DispatchMessageW(ctypes.byref(m))
                time.sleep(0.002)
            u32.DestroyWindow(h)
            u32.UnregisterClassW(cname, hinst)

        t_srv = threading.Thread(target=mock_ev_thread, daemon=True)
        t_srv.start()
        assert mock_ready.wait(timeout=2.0) and mock_hwnd_holder[0] != 0
        try:
            t_ipc0 = time.perf_counter()
            ipc_res = fsz._query_everything_ipc_parent(mock_dir, hwnd_override=mock_hwnd_holder[0])
            ipc_ms = (time.perf_counter() - t_ipc0) * 1000.0
            assert len(ipc_res) == 50, f"Expected 50 Everything IPC items, got {len(ipc_res)}"
            for kp, kv in expected_sizes.items():
                assert ipc_res[kp] == kv, f"Mismatch for {kp}: {ipc_res.get(kp)} != {kv}"
            assert ipc_ms < 100.0, f"Everything IPC too slow: {ipc_ms:.1f}ms"

            # Verify fs_list resolves all 50 sizes inline via Everything IPC
            api._folder_sizer._cache.clear()
            api._folder_sizer._ipc_fail_until = 0.0
            orig_find = api._folder_sizer._find_everything_ipc_hwnd
            api._folder_sizer._find_everything_ipc_hwnd = lambda: mock_hwnd_holder[0]
            try:
                t_fs0 = time.perf_counter()
                ev_fs = api.fs_list(mock_dir)
                fs_ms = (time.perf_counter() - t_fs0) * 1000.0
                assert len(ev_fs["items"]) == 50
                assert all(it["size"] >= 0 and it["size_source"] == "everything" for it in ev_fs["items"]), f"Bad items: {ev_fs['items'][:2]}"
                print(f"Everything IPC 50-folder test: IPC={ipc_ms:.2f}ms, inline fs_list={fs_ms:.2f}ms")
            finally:
                api._folder_sizer._find_everything_ipc_hwnd = orig_find
        finally:
            mock_stop.set()
            t_srv.join(timeout=2.0)

        # 12c. Verify Auto fallback (when IPC unavailable) is fast and has no per-folder stall
        sub_dirs = [os.path.join(mock_dir, f"folder_{idx:02d}") for idx in range(20)]
        fsz_bench = FolderSizer()
        fsz_bench._ipc_fail_until = time.monotonic() + 60.0
        done_auto = threading.Event()
        t_a0 = time.perf_counter()
        fsz_bench.resolve_batch(101, sub_dirs, mode="auto", on_done=lambda _: done_auto.set())
        assert done_auto.wait(timeout=2.0)
        auto_ms = (time.perf_counter() - t_a0) * 1000.0
        assert auto_ms < 500.0, f"Auto fallback stalled: {auto_ms:.1f}ms"
        print(f"Fail-fast Auto fallback 20-folder test: {auto_ms:.2f}ms")

        # 13. Test Explorer path resolution (including Windows folder shortcuts), folder creation, and inspect_paths
        rp = api.fs_resolve_path(sg)
        assert rp["ok"] is True and rp["kind"] == "dir"
        for shortcut in ("downloads", "documents", "desktop", "temp"):
            rs = api.fs_resolve_path(shortcut)
            assert rs["ok"] is True and rs["kind"] == "dir", f"Shortcut failed for {shortcut}: {rs}"
        mk = api.fs_create_folder(tmp, "new_sub")
        assert mk["ok"] is True and os.path.isdir(mk["path"])
        sub_temp = os.path.join(tempfile.gettempdir(), f"prism_sub_{os.getpid()}")
        os.makedirs(sub_temp, exist_ok=True)
        try:
            rs_sub = api.fs_resolve_path(f"temp\\{os.path.basename(sub_temp)}")
            assert rs_sub["ok"] is True and rs_sub["kind"] == "dir", f"temp\\sub failed: {rs_sub}"
        finally:
            shutil.rmtree(sub_temp, ignore_errors=True)
        insp = api.inspect_paths([sg, old_file])
        assert len(insp) == 2 and insp[0]["is_dir"] is True and insp[0]["size"] == -1
        cb_res = api.copy_to_clipboard("prism_test_clip")
        assert "ok" in cb_res

        # 13b. Test extract to archive-named subfolder (create_subfolder=True) & conflict check
        ext_root = os.path.join(tmp, "ext_sub_root")
        os.makedirs(ext_root, exist_ok=True)
        assert api.check_extract_conflicts(arc, ext_root, create_subfolder=True)["has_conflicts"] is False
        api.start_extract(arc, ext_root, overwrite_mode="overwrite", create_subfolder=True)
        for _ in range(100):
            if not api._is_busy:
                break
            time.sleep(0.05)
        expected_sub_file = os.path.join(ext_root, "test", "old_log.txt")
        assert os.path.isfile(expected_sub_file), f"Expected extracted file at {expected_sub_file}"

        # 13c. Test Ultra (--level 9) directory compression on mixed PNG + random media + JSON (no bad_alloc)
        ultra_dir = os.path.join(tmp, "ultra_mix")
        os.makedirs(ultra_dir, exist_ok=True)
        import zlib as _zlib
        raw_png_pixels = b"\x00" + (b"\x10\x20\x30" * 64)
        idat = _zlib.compress(raw_png_pixels * 32, level=6)
        with open(os.path.join(ultra_dir, "sample.png"), "wb") as f:
            f.write(b"\x89PNG\r\n\x1a\n" + struct.pack(">I", len(idat)) + b"IDAT" + idat + b"\x00\x00\x00\x00")
        with open(os.path.join(ultra_dir, "photo.jpg"), "wb") as f:
            f.write(b"\xff\xd8\xff\xe0" + os.urandom(200000))
        with open(os.path.join(ultra_dir, "meta.json"), "wb") as f:
            f.write(b'{"item":"instagram_post","likes":42}\n' * 1500)
        ultra_arc = os.path.join(tmp, "ultra_mix.prism")
        prism_exe = prism.find_prism_exe()
        no_win = getattr(subprocess, "CREATE_NO_WINDOW", 0)
        u_comp = subprocess.run(
            [prism_exe, "c", ultra_dir, ultra_arc, "--level", "9", "-y"],
            capture_output=True, text=True, creationflags=no_win
        )
        assert u_comp.returncode == 0, f"Ultra pack failed: {u_comp.stdout}\n{u_comp.stderr}"
        u_test = subprocess.run(
            [prism_exe, "t", ultra_arc, "--sha256"],
            capture_output=True, text=True, creationflags=no_win
        )
        assert u_test.returncode == 0, f"Ultra verify failed: {u_test.stdout}\n{u_test.stderr}"

        # 13d. Test SubGreen RGBA directory precomp + Multi-IDAT PNG precomp (L5 + SHA-256)
        adv_dir = os.path.join(tmp, "adv_precomp")
        os.makedirs(adv_dir, exist_ok=True)
        # 256 KB correlated RGBA texture where R-G and B-G are smoother than R, B
        px = bytearray()
        for idx in range(65536):
            g = (idx // 4) & 0xFF
            r = (g + 12) & 0xFF
            b = (g + 240) & 0xFF
            px.extend((r, g, b, 255))
        with open(os.path.join(adv_dir, "tex_rgba.raw"), "wb") as f:
            f.write(px)
        # Multi-IDAT PNG split across 3 consecutive IDAT chunks
        raw_png_big = (b"\x00" + (b"\x12\x34\x56" * 32)) * 200
        z_big = _zlib.compress(raw_png_big, level=6)
        c1, c2 = len(z_big) // 3, (2 * len(z_big)) // 3
        parts = [z_big[:c1], z_big[c1:c2], z_big[c2:]]
        with open(os.path.join(adv_dir, "multi_idat.png"), "wb") as f:
            f.write(b"\x89PNG\r\n\x1a\n")
            for pt in parts:
                crc_v = _zlib.crc32(b"IDAT" + pt) & 0xFFFFFFFF
                f.write(struct.pack(">I", len(pt)) + b"IDAT" + pt + struct.pack(">I", crc_v))
            f.write(b"\x00\x00\x00\x00IEND\xaeB`\x82")
        adv_arc = os.path.join(tmp, "adv_precomp.prism")
        assert subprocess.run([prism_exe, "c", adv_dir, adv_arc, "--level", "5", "-y"], capture_output=True, creationflags=no_win).returncode == 0
        assert subprocess.run([prism_exe, "t", adv_arc, "--sha256"], capture_output=True, creationflags=no_win).returncode == 0

        # 13e. Test Smart Media Optimization (WebP lossless PNG + manifest + independent restore)
        from gui import media_opt
        caps = media_opt.detect_media_capabilities()
        assert "webp_available" in caps
        if caps["webp_available"]:
            m_src = os.path.join(tmp, "media_src")
            os.makedirs(m_src, exist_ok=True)
            # Create a 64x64 uncompressed-ish PNG so WebP lossless shrinks it >2%
            scanline = b"\x00" + (b"\x10\x20\x30" * 64)
            z_raw = _zlib.compress(scanline * 64, level=1)
            ihdr = struct.pack(">IIBBBBB", 64, 64, 8, 2, 0, 0, 0)
            with open(os.path.join(m_src, "pic.png"), "wb") as f:
                f.write(b"\x89PNG\r\n\x1a\n")
                for ctype, cdata in [(b"IHDR", ihdr), (b"IDAT", z_raw), (b"IEND", b"")]:
                    f.write(struct.pack(">I", len(cdata)) + ctype + cdata + struct.pack(">I", _zlib.crc32(ctype + cdata) & 0xFFFFFFFF))
            m_arc = os.path.join(tmp, "media_opt.prism")
            api.start_compress([m_src], m_arc, level=5, overwrite_mode="overwrite", image_mode="webp", video_mode="off")
            for _ in range(200):
                if not api._is_busy:
                    break
                time.sleep(0.05)
            assert os.path.isfile(m_arc)
            m_info = api.inspect_archive_media(m_arc)
            assert m_info["has_media_manifest"] is True and m_info["image_count"] == 1

            out_mod = os.path.join(tmp, "out_modern")
            api.start_extract(m_arc, out_mod, overwrite_mode="overwrite", restore_images=False, restore_videos=False)
            for _ in range(200):
                if not api._is_busy:
                    break
                time.sleep(0.05)
            assert os.path.isfile(os.path.join(out_mod, "pic.webp")) and not os.path.exists(os.path.join(out_mod, media_opt.MANIFEST_NAME))

            out_rest = os.path.join(tmp, "out_restored")
            api.start_extract(m_arc, out_rest, overwrite_mode="overwrite", restore_images=True, restore_videos=False)
            for _ in range(200):
                if not api._is_busy:
                    break
                time.sleep(0.05)
            assert os.path.isfile(os.path.join(out_rest, "pic.png")) and not os.path.exists(os.path.join(out_rest, media_opt.MANIFEST_NAME))

        # 14. Test Benchmarks (corpus normalization + custom benchmark vs Python LZMA2)
        b_data = api.get_benchmark_data()
        assert b_data["ok"] is True and len(b_data["data"]) >= 1
        assert "prism" in b_data["data"][0] and "lzma2" in b_data["data"][0]
        from pathlib import Path
        api._custom_bench_file = Path(tmp) / "custom_bench.json"
        cb = api._run_custom_benchmark_sync(old_file, level=5, compare_lzma2=True, verify_sha256=True)
        assert cb["ok"] is True and cb["record"]["prism_bytes"] > 0 and cb["record"]["lzma2_bytes"] > 0
        assert len(api.get_custom_benchmarks()) == 1

        # 15. Test expanded Settings & reset_settings
        s_upd = api.save_settings({"size_unit": "MiB (IEC 1024)", "default_level": 9, "folder_size_mode": "native"})
        assert s_upd["size_unit"] == "MiB (IEC 1024)" and s_upd["default_level"] == 9
        s_rst = api.reset_settings()
        assert s_rst["size_unit"] == "MB (1024)" and s_rst["default_level"] == 9

        # 16. Test cancel_task during compression
        c_arc = os.path.join(tmp, "cancelled.prism")
        api.start_compress([m_src if caps.get("webp_available") else old_file], c_arc, level=9, overwrite_mode="overwrite", image_mode="hybrid", video_mode="off")
        time.sleep(0.05)
        c_res = api.cancel_task()
        assert c_res["ok"] is True and api._cancel_requested is True
        for _ in range(200):
            if not api._is_busy:
                break
            time.sleep(0.05)
        assert not api._is_busy, "Backend remained busy after cancel_task()"

        # 17. Test standalone Media Re-encode, Restore, and live stats events
        if caps.get("webp_available"):
            assert m_info.get("has_restorable_images") is True
            reenc_out = os.path.join(tmp, "reenc_out")
            with open(os.path.join(m_src, "note.txt"), "w", encoding="utf-8") as nf:
                nf.write("keep me")
            events = []
            orig_emit = api._emit
            api._emit = lambda ev, pl: (events.append((ev, pl)), orig_emit(ev, pl))
            try:
                r1 = api.start_media_reencode([m_src], output_dir=reenc_out, image_mode="webp", video_mode="off", output_mode="folder", copy_non_media=True, write_manifest=True)
                assert r1["ok"] is True
                for _ in range(200):
                    if not api._is_busy:
                        break
                    time.sleep(0.05)
                assert not api._is_busy
                assert os.path.isfile(os.path.join(reenc_out, "pic.webp"))
                assert os.path.isfile(os.path.join(reenc_out, "note.txt"))
                assert os.path.isfile(os.path.join(reenc_out, media_opt.MANIFEST_NAME))
                prog_evs = [pl for ev, pl in events if ev == "task_progress"]
                done_evs = [pl for ev, pl in events if ev == "task_done" and pl.get("task") == "media_reencode"]
                assert prog_evs and any(p.get("processed_bytes", 0) > 0 for p in prog_evs), f"Missing live stats: {prog_evs}"
                assert done_evs and done_evs[-1]["ok"] is True and done_evs[-1]["converted_count"] == 1

                rest_out = os.path.join(tmp, "rest_out")
                r2 = api.start_media_restore([reenc_out], output_dir=rest_out, restore_images=True, restore_videos=False, output_mode="folder")
                assert r2["ok"] is True
                for _ in range(200):
                    if not api._is_busy:
                        break
                    time.sleep(0.05)
                assert not api._is_busy
                assert os.path.isfile(os.path.join(rest_out, "pic.png"))
            finally:
                api._emit = orig_emit

        # 18. Test Storage Optimizer media scanning & in-place re-encode
        if caps.get("webp_available"):
            opt_m_dir = os.path.join(tmp, "opt_media_dir")
            os.makedirs(opt_m_dir, exist_ok=True)
            shutil.copy2(os.path.join(m_src, "pic.png"), os.path.join(opt_m_dir, "pic.png"))
            scan_with_media = scanner.scan([opt_m_dir], min_age_days=0, min_size_mb=0.0001, include_media=True)
            assert "skipped_system_dirs" in scan_with_media and "skipped_access_denied" in scan_with_media
            assert scan_with_media["total_candidates"] >= 1 and scan_with_media["media_est_saved_bytes"] > 0
            assert any(c.get("recommended_action") == "reencode" for c in scan_with_media["candidates"])

            # Loose small media files inside a container folder ("Pictures")
            pic_root = os.path.join(tmp, "Pictures")
            os.makedirs(pic_root, exist_ok=True)
            for idx in range(3):
                shutil.copy2(os.path.join(m_src, "pic.png"), os.path.join(pic_root, f"small_{idx}.png"))
            sz_one = os.path.getsize(os.path.join(m_src, "pic.png"))
            loose_scan = scanner.scan([pic_root], min_age_days=0, min_size_mb=(sz_one * 1.5) / 1048576.0, include_media=True)
            assert loose_scan["total_candidates"] >= 1 and any(c.get("recommended_action") == "reencode" for c in loose_scan["candidates"])

            scan_no_media = scanner.scan([opt_m_dir], min_age_days=0, min_size_mb=0.0001, include_media=False)
            assert scan_no_media["total_candidates"] == 0

            opt_events = []
            orig_emit2 = api._emit
            api._emit = lambda ev, pl: (opt_events.append((ev, pl)), orig_emit2(ev, pl))
            try:
                opt_reenc = api.reencode_optimizer_items([opt_m_dir], image_mode="webp", video_mode="off", output_mode="inplace")
                assert opt_reenc["ok"] is True and opt_reenc["converted_count"] >= 1 and opt_reenc["saved_bytes"] > 0
                assert os.path.isfile(os.path.join(opt_m_dir, "pic.webp"))
                assert any(ev == "task_progress" for ev, _ in opt_events)
                rescan_opt = scanner.scan([opt_m_dir], min_age_days=0, min_size_mb=0.0001, include_media=True)
                assert rescan_opt["total_candidates"] == 0 and rescan_opt["skipped_already_optimized"] >= 1

                # Mixed folder: 1 MB incompressible .jxl + 50 KB compressible .json -> must NOT inflate to 50%+
                mixed_parent = os.path.join(tmp, "mixed_parent")
                mixed_dir = os.path.join(mixed_parent, "mixed_jxl_dir")
                os.makedirs(mixed_dir, exist_ok=True)
                with open(os.path.join(mixed_dir, "photo.jxl"), "wb") as jf:
                    jf.write(os.urandom(1024 * 1024))
                with open(os.path.join(mixed_dir, "meta.json"), "wb") as tf:
                    tf.write(b'{"a": "hello world"}\n' * 2500)
                mixed_scan = scanner.scan([mixed_parent], min_age_days=0, min_size_mb=0.1, include_media=True)
                for c in mixed_scan["candidates"]:
                    assert c["est_savings_pct"] < 10.0, f"Inaccurate inflated estimate: {c}"
            finally:
                api._emit = orig_emit2

            # 19. Test get_media_preview (image, webp, and folder thumbnail grid)
            p_png = api.get_media_preview(os.path.join(m_src, "pic.png"))
            assert p_png["ok"] is True and p_png["kind"] == "image" and p_png["data_url"].startswith("data:image/png;base64,")
            p_webp = api.get_media_preview(os.path.join(opt_m_dir, "pic.webp"))
            assert p_webp["ok"] is True and p_webp["kind"] == "image" and p_webp["data_url"].startswith("data:image/webp;base64,")
            p_dir = api.get_media_preview(opt_m_dir)
            assert p_dir["ok"] is True and p_dir["kind"] == "folder" and p_dir["image_count"] >= 1
            assert len(p_dir["samples"]) >= 1 and p_dir["samples"][0]["thumb_data_url"].startswith("data:image/")

        # 20. Test compress_cold_items emits live task_progress and real task_done totals
        cold_ev = []
        orig_emit3 = api._emit
        api._emit = lambda ev, pl: (cold_ev.append((ev, pl)), orig_emit3(ev, pl))
        try:
            cold_f = os.path.join(tmp, "cold_stats.txt")
            with open(cold_f, "wb") as cf:
                cf.write(b"PRISM Optimizer live stats test line\n" * 4000)
            c_res = api.compress_cold_items([{"path": cold_f, "size_bytes": os.path.getsize(cold_f), "est_saved_bytes": 100000}], level=5, recycle_originals=False, permanent_delete=True)
            assert c_res["ok"] is True and c_res["results"][0]["ok"] is True
            assert any(ev == "task_progress" for ev, _ in cold_ev), "Expected live task_progress events"
            done_c = [pl for ev, pl in cold_ev if ev == "task_done" and pl.get("task") == "optimize"]
            assert done_c and done_c[-1]["orig_bytes"] > 0 and done_c[-1]["out_bytes"] > 0 and done_c[-1]["avg_speed_bps"] > 0

            # Incompressible file -> No-Waste Gate skips it and reports ok=False + clear reason
            cold_ev.clear()
            rand_f = os.path.join(tmp, "incomp_stats.bin")
            with open(rand_f, "wb") as rf:
                rf.write(os.urandom(120000))
            c_skip = api.compress_cold_items([{"path": rand_f, "size_bytes": os.path.getsize(rand_f), "est_saved_bytes": 0}], level=5, recycle_originals=False, permanent_delete=False)
            assert c_skip["results"][0].get("skipped") is True
            done_skip = [pl for ev, pl in cold_ev if ev == "task_done" and pl.get("task") == "optimize"]
            assert done_skip and done_skip[-1]["ok"] is False and "No-Waste Gate" in done_skip[-1]["error"]
        finally:
            api._emit = orig_emit3

    # 21) Streaming Archive Repack (single_streaming + cross-batch dedup): inspect, cancel/checkpoint, resume, verify & decompress
    with tempfile.TemporaryDirectory(prefix="prism_repack_test_") as tmp_rp:
        import hashlib, zipfile
        from PIL import Image
        from gui import repacker
        zpath = os.path.join(tmp_rp, "bundle.zip")
        out_rp = os.path.join(tmp_rp, "bundle_out")
        f1 = os.path.join(tmp_rp, "alpha.png")
        Image.new("RGBA", (256, 256), (20, 40, 80, 255)).save(f1, compress_level=1)
        shared_blob = b"SHARED_ENGINE_DLL_BYTES_" * 5000
        shared_sha = hashlib.sha256(shared_blob).hexdigest()
        with zipfile.ZipFile(zpath, "w") as zf:
            zf.write(f1, "gameA/alpha.png")
            zf.writestr("gameA/shared.dll", shared_blob)
            zf.writestr("gameB/readme.txt", "PRISM streaming repack test " * 200)
            zf.writestr("gameB/shared.dll", shared_blob)
        info = repacker.inspect_archive_for_repack(zpath, out_rp)
        assert info["ok"] is True and info["folder_count"] == 2 and info["recommended_mode"] == "single_streaming"
        def _cancel_after_one():
            return os.path.isfile(os.path.join(out_rp, repacker.STATE_FILE))
        try:
            repacker.repack_archive_streaming(zpath, out_rp, mode="single_streaming", level=5, image_mode="native", cancel_check=_cancel_after_one, _batch_cap_override=1)
        except RuntimeError:
            pass
        assert os.path.isfile(zpath), "Original archive must stay untouched on cancel"
        assert os.path.isfile(os.path.join(out_rp, repacker.STATE_FILE)), "Checkpoint must exist after cancel"
        rp_res = repacker.repack_archive_streaming(zpath, out_rp, mode="single_streaming", level=5, image_mode="native", orig_policy="keep", _batch_cap_override=1)
        assert rp_res["ok"] is True and len(rp_res["archives"]) == 1
        assert rp_res.get("dedup_files_saved", 0) >= 1 and rp_res.get("dedup_bytes_saved", 0) == len(shared_blob)
        single_arc = rp_res["archives"][0]
        assert not os.path.exists(os.path.join(out_rp, repacker.STATE_FILE))
        assert prism.verify_bench(single_arc, compute_sha256=True)["ok"] is True
        _, entries_rp = prism.list_entries(single_arc)
        entry_paths = {e["path"].replace("\\", "/") for e in entries_rp}
        assert {"gameA/alpha.png", "gameA/shared.dll", "gameB/readme.txt", "gameB/shared.dll"} <= entry_paths
        assert "__prism_dedup_links__.tsv" not in entry_paths
        ext_rp = os.path.join(tmp_rp, "extracted")
        prism.decompress(single_arc, ext_rp, check=True, overwrite=True)
        assert os.path.isfile(os.path.join(ext_rp, "gameA", "alpha.png"))
        assert os.path.isfile(os.path.join(ext_rp, "gameB", "readme.txt"))
        assert hashlib.sha256(open(os.path.join(ext_rp, "gameA", "shared.dll"), "rb").read()).hexdigest() == shared_sha
        assert hashlib.sha256(open(os.path.join(ext_rp, "gameB", "shared.dll"), "rb").read()).hexdigest() == shared_sha

        # Also test PrismApi.start_repack_archive async worker & live events
        bad_rp = api.start_repack_archive(os.path.join(tmp_rp, "missing.zip"))
        assert bad_rp["ok"] is False and "not found" in bad_rp["error"].lower()
        rp_events = []
        done_evt = threading.Event()
        orig_emit4 = api._emit
        def _cap_rp(ev, pl):
            rp_events.append((ev, pl))
            if ev == "task_done" and pl.get("task") == "repack":
                done_evt.set()
        api._emit = _cap_rp
        try:
            out_api_rp = os.path.join(tmp_rp, "api_out")
            st_rp = api.start_repack_archive(zpath, output_dir=out_api_rp, mode="single_streaming", level=5)
            assert st_rp["ok"] is True
            assert done_evt.wait(timeout=30), "start_repack_archive timed out"
            done_pl = [pl for ev, pl in rp_events if ev == "task_done" and pl.get("task") == "repack"]
            assert done_pl and done_pl[-1]["ok"] is True
            assert any(ev == "task_start" for ev, _ in rp_events)
            assert any(ev == "task_progress" for ev, _ in rp_events)
            assert api._is_busy is False
        finally:
            api._emit = orig_emit4

    # 22) Live speed / processed / ETA / ratio progress parsing (compress, extract, scanner) + media stage bypass
    with tempfile.TemporaryDirectory(prefix="prism_prog_test_") as tmp_p:
        import gui.media_opt as mo
        import gui.scanner as gs
        src_p = os.path.join(tmp_p, "src_folder")
        os.makedirs(src_p, exist_ok=True)
        payload_path = os.path.join(src_p, "big_mix.bin")
        with open(payload_path, "wb") as lf:
            # Mix compressible JSON/text with pseudo-random bytes so Compressing emits realistic out_bytes & ratio_pct
            lf.write(os.urandom(3 * 1024 * 1024) + (b'{"key":"prism_telemetry_record","val":1234567890}\n' * 60000))
        with open(os.path.join(src_p, "extra.json"), "wb") as ef:
            ef.write(b'{"prism":"telemetry_extra","seq":[1,2,3,4,5]}\n' * 20000)
        arc_p = os.path.join(tmp_p, "telemetry.prism")

        prog_events = []
        done_ev = threading.Event()
        orig_emit5 = api._emit
        def _cap_prog(ev, pl):
            prog_events.append((ev, dict(pl)))
            if ev == "task_done" and pl.get("task") == "compress":
                done_ev.set()
        api._emit = _cap_prog
        try:
            st_c = api.start_compress(
                [src_p], arc_p, level=5, auto_verify=False,
                image_mode="native", video_mode="native", audio_mode="native",
            )
            assert st_c["ok"] is True
            assert done_ev.wait(timeout=30), "start_compress telemetry test timed out"
        finally:
            api._emit = orig_emit5

        tp = [pl for ev, pl in prog_events if ev == "task_progress" and pl.get("processed_bytes", 0) > 0]
        assert tp, f"Expected task_progress with processed_bytes > 0, got {[pl for ev, pl in prog_events if ev == 'task_progress']}"
        assert any(pl.get("speed_bps", 0) > 0 for pl in tp), f"Expected speed_bps > 0 in {tp}"
        comp_tp = [pl for pl in tp if "Compressing" in pl.get("msg", "") and pl.get("out_bytes", 0) > 0]
        assert comp_tp and any(pl.get("ratio_pct", 0) > 0 for pl in comp_tp), f"Expected live out_bytes & ratio_pct during Compressing, got {tp}"

        # Test api.start_extract live progress telemetry
        ext_p = os.path.join(tmp_p, "ext_out")
        ext_events = []
        done_ext = threading.Event()
        orig_emit6 = api._emit
        def _cap_ext(ev, pl):
            ext_events.append((ev, dict(pl)))
            if ev == "task_done" and pl.get("task") == "extract":
                done_ext.set()
        api._emit = _cap_ext
        try:
            st_e = api.start_extract(arc_p, ext_p, overwrite_mode="overwrite")
            assert st_e["ok"] is True
            assert done_ext.wait(timeout=30), "start_extract telemetry test timed out"
        finally:
            api._emit = orig_emit6

        ext_done = [pl for ev, pl in ext_events if ev == "task_done" and pl.get("task") == "extract"]
        assert ext_done and ext_done[-1]["ok"] is True, f"start_extract failed: {ext_done}"
        ext_tp = [pl for ev, pl in ext_events if ev == "task_progress" and pl.get("processed_bytes", 0) > 0]
        assert ext_tp, f"Expected extract task_progress with processed_bytes > 0, got {[pl for ev, pl in ext_events if ev == 'task_progress']}"
        assert any(pl.get("speed_bps", 0) > 0 for pl in ext_tp), f"Expected extract speed_bps > 0 in {ext_tp}"
        assert any(pl.get("out_bytes", 0) > 0 and pl.get("ratio_pct", 0) > 0 for pl in ext_tp), f"Expected extract out_bytes & ratio_pct > 0 in {ext_tp}"

        # Test scanner._run_prism_with_progress live progress telemetry
        scan_arc = os.path.join(tmp_p, "scanner_telemetry.prism")
        scan_stats = []
        gs._run_prism_with_progress(src_p, scan_arc, level=5, orig_bytes=0, stats_cb=lambda d: scan_stats.append(dict(d)))
        assert os.path.isfile(scan_arc)
        scan_tp = [pl for pl in scan_stats if pl.get("processed_bytes", 0) > 0]
        assert scan_tp, f"Expected scanner telemetry processed_bytes > 0, got {scan_stats}"
        assert any(pl.get("speed_bps", 0) > 0 for pl in scan_tp), f"Expected scanner speed_bps > 0 in {scan_tp}"
        assert any(pl.get("out_bytes", 0) > 0 and pl.get("ratio_pct", 0) > 0 for pl in scan_tp), f"Expected scanner out_bytes & ratio_pct > 0 in {scan_tp}"

        # Also test prepare_media_stage allow_skip_stage=True vs allow_skip_stage=False & hardlink fallback
        stage_bypass = os.path.join(tmp_p, "stage_bypass")
        out_src, st_bypass = mo.prepare_media_stage([src_p], stage_bypass, image_mode="native", video_mode="native", audio_mode="native", allow_skip_stage=True)
        assert out_src == src_p and st_bypass.get("skipped_stage") is True and not os.path.exists(stage_bypass)

        stage_keep = os.path.join(tmp_p, "stage_keep")
        out_keep, st_keep = mo.prepare_media_stage([src_p], stage_keep, image_mode="native", video_mode="native", audio_mode="native", allow_skip_stage=False)
        assert out_keep == stage_keep and not st_keep.get("skipped_stage")
        assert os.path.isfile(os.path.join(stage_keep, "big_mix.bin"))

        # Mixed folder: non-media file should be hardlinked into stage_dir on same NTFS volume
        from PIL import Image
        Image.new("RGBA", (64, 64), (10, 20, 30, 255)).save(os.path.join(src_p, "img.png"))
        stage_mix = os.path.join(tmp_p, "stage_mix")
        out_mix, _ = mo.prepare_media_stage([src_p], stage_mix, image_mode="native", video_mode="off", audio_mode="off", allow_skip_stage=True)
        staged_log = os.path.join(out_mix, "big_mix.bin")
        assert os.path.isfile(staged_log) and os.path.getsize(staged_log) == os.path.getsize(payload_path)
        try:
            probe_hl = os.path.join(tmp_p, "hl_probe.bin")
            os.link(payload_path, probe_hl)
            assert os.path.samefile(payload_path, staged_log)
        except OSError:
            pass  # Sandbox / cross-FS fallback to shutil.copy2

        # Test benchmark progress telemetry (5-field [PROGRESS] parsing) and _emit_loop task_done ordering
        bench_events = []
        done_bm = threading.Event()
        orig_emit7 = api._emit
        def _cap_bm(ev, pl):
            bench_events.append((ev, dict(pl)))
            if ev == "task_done" and pl.get("task") == "benchmark":
                done_bm.set()
        api._emit = _cap_bm
        try:
            st_bm = api.start_custom_benchmark(src_p, level=5, compare_lzma2=False, verify_sha256=False)
            assert st_bm["ok"] is True
            assert done_bm.wait(timeout=30), "start_custom_benchmark telemetry test timed out"
        finally:
            api._emit = orig_emit7
        bm_tp = [pl for ev, pl in bench_events if ev == "task_progress" and pl.get("processed_bytes", 0) > 0]
        assert bm_tp, f"Expected benchmark task_progress with processed_bytes > 0, got {bench_events}"
        assert any(pl.get("speed_bps", 0) > 0 and pl.get("out_bytes", 0) > 0 and pl.get("ratio_pct", 0) > 0 for pl in bm_tp), f"Expected benchmark speed/out/ratio > 0 in {bm_tp}"

        # _emit_loop must never deliver stale task_progress after task_done
        js_calls = []
        class _MockWin:
            def evaluate_js(self, code):
                js_calls.append(code)
        old_win = api._window
        api._window = _MockWin()
        try:
            with api._emit_lock:
                api._emit_queue.clear()
                api._emit_latest_progress = None
                api._emit_latest_progress = ("task_progress", {"task": "compress", "pct": 95})
                api._emit_queue.append(("task_done", {"task": "compress", "ok": True}))
                api._emit_cv.notify()
            time.sleep(0.15)
        finally:
            api._window = old_win
        assert any('"task_done"' in c for c in js_calls) and not any('"task_progress"' in c for c in js_calls), f"Stale task_progress leaked past task_done: {js_calls}"

    # 23) Giant single-file multi-part split & SHA-256 round-trip + EcoQoS check
    if os.name == "nt":
        import gui.backend as gb
        assert gb._disable_win_ecoqos() is True
    with tempfile.TemporaryDirectory(prefix="prism_split_test_") as tmp_s:
        import hashlib
        src_s = os.path.join(tmp_s, "giant_dir")
        os.makedirs(src_s, exist_ok=True)
        giant_p = os.path.join(src_s, "pakchunk0.ucas")
        with open(giant_p, "wb") as gf:
            # 14 MB single file with mixed repetitive + random blocks
            for bi in range(14):
                gf.write((b"UE5_PAK_BLOCK_" * 36000) if (bi % 2 == 0) else os.urandom(1024 * 1024))
        orig_sha = hashlib.sha256(open(giant_p, "rb").read()).hexdigest()
        arc_s = os.path.join(tmp_s, "giant.prism")
        ext_s = os.path.join(tmp_s, "giant_ext")

        old_pl = os.environ.get("PRISM_PART_LIMIT_MB")
        old_rb = os.environ.get("PRISM_RAM_BUDGET_MB")
        os.environ["PRISM_PART_LIMIT_MB"] = "4"
        os.environ["PRISM_RAM_BUDGET_MB"] = "512"
        split_ev = []
        done_sp = threading.Event()
        orig_emit8 = api._emit
        def _cap_sp(ev, pl):
            split_ev.append((ev, dict(pl)))
            if ev == "task_done" and pl.get("task") in ("compress", "extract"):
                done_sp.set()
        api._emit = _cap_sp
        try:
            st_sc = api.start_compress([src_s], arc_s, level=9, auto_verify=False, image_mode="off", video_mode="off", audio_mode="off")
            assert st_sc["ok"] is True
            assert done_sp.wait(timeout=60), "giant single-file compress timed out"
            done_sp.clear()

            sp_tp = [pl for ev, pl in split_ev if ev == "task_progress" and pl.get("processed_bytes", 0) > 0]
            assert sp_tp and any(pl.get("speed_bps", 0) > 0 and pl.get("out_bytes", 0) > 0 for pl in sp_tp), f"Expected live telemetry on split compress: {split_ev}"

            # prism l must show logical pakchunk0.ucas, not __prism_split__
            lp = subprocess.run([prism.find_prism_exe(), "l", arc_s], capture_output=True, text=True, check=True)
            assert "pakchunk0.ucas" in lp.stdout and "__prism_split__" not in lp.stdout, f"Unexpected list output:\n{lp.stdout}"

            st_se = api.start_extract(arc_s, ext_s, overwrite_mode="overwrite")
            assert st_se["ok"] is True
            assert done_sp.wait(timeout=60), "giant single-file extract timed out"
        finally:
            api._emit = orig_emit8
            if old_pl is None:
                os.environ.pop("PRISM_PART_LIMIT_MB", None)
            else:
                os.environ["PRISM_PART_LIMIT_MB"] = old_pl
            if old_rb is None:
                os.environ.pop("PRISM_RAM_BUDGET_MB", None)
            else:
                os.environ["PRISM_RAM_BUDGET_MB"] = old_rb

        ext_giant = os.path.join(ext_s, "pakchunk0.ucas")
        assert os.path.isfile(ext_giant), "Reconstructed pakchunk0.ucas missing"
        assert not os.path.exists(os.path.join(ext_s, "__prism_split__")), "Leftover __prism_split__ dir"
        assert not os.path.exists(os.path.join(ext_s, "__prism_split_manifest__.tsv")), "Leftover split manifest"
        assert hashlib.sha256(open(ext_giant, "rb").read()).hexdigest() == orig_sha, "SHA-256 mismatch on split reconstruct"

    api._cleanup()
    print("All PRISM Studio backend, scanner, and vault tests PASSED!")


if __name__ == "__main__":
    main()
