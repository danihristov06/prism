"""Crash-safe, resumable, low-storage streaming archive recompression to PRISM."""

import collections
import hashlib
import json
import os
import shutil
import struct
import subprocess
import tarfile
import tempfile
import time
import zipfile
from typing import Callable, Optional

import prism
from gui import media_opt, scanner

ARCHIVE_EXTS = {".7z", ".zip", ".tar", ".gz", ".tgz", ".xz", ".rar", ".prism"}
STATE_FILE = "__prism_repack_state__.json"
DEDUP_MANIFEST = "__prism_dedup_links__.tsv"
_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
FLAG_DIR = 1 << 6
FLAG_MULTI_PART = 1 << 9


def find_7z_exe() -> str:
    for cand in ("7z", "7za"):
        hit = shutil.which(cand)
        if hit:
            return hit
    for p in (
        r"C:\Program Files\7-Zip\7z.exe",
        r"C:\Program Files (x86)\7-Zip\7z.exe",
        os.path.join(os.environ.get("LOCALAPPDATA", ""), "Microsoft", "WindowsApps", "7z.EXE"),
    ):
        if p and os.path.isfile(p):
            return p
    return ""


def _default_output_dir(archive_path: str) -> str:
    ap = os.path.abspath(archive_path)
    parent = os.path.dirname(ap)
    stem = os.path.splitext(os.path.basename(ap))[0]
    if stem.lower().endswith(".tar"):
        stem = stem[:-4]
    return os.path.join(parent, stem)


def _list_entries_generic(archive_path: str) -> list[tuple[str, int, str]]:
    """Return list of (rel_path, uncompressed_size, crc_hex) for files in archive."""
    low = archive_path.lower()
    if low.endswith(".zip"):
        out = []
        with zipfile.ZipFile(archive_path, "r") as zf:
            for info in zf.infolist():
                if not info.is_dir():
                    out.append((info.filename.replace("\\", "/"), int(info.file_size), f"{info.CRC:08x}"))
        return out
    if low.endswith(".tar") or low.endswith(".tgz") or ".tar." in os.path.basename(low):
        out = []
        with tarfile.open(archive_path, "r:*") as tf:
            for m in tf.getmembers():
                if m.isfile():
                    out.append((m.name.replace("\\", "/"), int(m.size), ""))
        return out
    if low.endswith(".prism"):
        _, entries = prism.list_entries(archive_path)
        return [(e["path"].replace("\\", "/"), int(e.get("size", 0)), "") for e in entries if e.get("kind") != "dir"]

    sz_exe = find_7z_exe()
    if not sz_exe:
        raise RuntimeError("7z executable not found to inspect archive")
    res = subprocess.run(
        [sz_exe, "l", "-slt", archive_path],
        capture_output=True, text=True, encoding="utf-8", errors="replace", creationflags=_NO_WINDOW,
    )
    if res.returncode != 0:
        raise RuntimeError((res.stderr or res.stdout or "7z list failed").strip())
    out = []
    cur: dict[str, str] = {}
    in_entries = False
    def _is_7z_dir(rec: dict[str, str]) -> bool:
        return rec.get("Folder") == "+" or rec.get("Attributes", "").upper().startswith("D")
    for line in res.stdout.splitlines():
        if line.startswith("----------"):
            in_entries = True
            cur = {}
            continue
        if not in_entries:
            continue
        if line == "":
            if "Path" in cur and not _is_7z_dir(cur):
                out.append((cur["Path"].replace("\\", "/"), int(cur.get("Size") or 0), (cur.get("CRC") or "").lower()))
            cur = {}
        elif " = " in line:
            k, v = line.split(" = ", 1)
            cur[k] = v
    if "Path" in cur and not _is_7z_dir(cur):
        out.append((cur["Path"].replace("\\", "/"), int(cur.get("Size") or 0), (cur.get("CRC") or "").lower()))
    return out


def _safe_group_items(entries: list[tuple[str, int, str]]) -> list[dict]:
    groups: dict[str, list[tuple[str, int, str]]] = collections.defaultdict(list)
    for rel, sz, crc in entries:
        clean = rel.lstrip("/")
        if "/" in clean:
            top = clean.split("/", 1)[0]
            groups[top].append((clean, sz, crc))
        else:
            groups["_root_files"].append((clean, sz, crc))
    items = []
    for name, flist in groups.items():
        total_sz = sum(sz for _, sz, _ in flist)
        sigs = {(sz, crc) for _, sz, crc in flist if sz > 0 and crc}
        items.append({
            "name": name,
            "is_root_files": (name == "_root_files"),
            "size_bytes": total_sz,
            "file_count": len(flist),
            "entries": [p for p, _, _ in flist],
            "file_sigs": {p: (sz, crc) for p, sz, crc in flist},
            "sigs": sigs,
        })
    items.sort(key=lambda x: x["size_bytes"], reverse=True)
    return items


def _build_adaptive_batches(items: list[dict], free_bytes: int, batch_cap_override: Optional[int] = None) -> list[list[dict]]:
    """Group smaller folders into disk-safe solid batches to preserve cross-folder compression."""
    if batch_cap_override is not None:
        safe_cap = batch_cap_override
    else:
        safe_cap = min(int(3.5 * 1024**3), max(512 * 1024**2, int((free_bytes - 2 * 1024**3) * 0.45)))
    batches: list[list[dict]] = []
    batch_sizes: list[int] = []
    batch_sigs: list[set] = []
    for it in items:
        if it["size_bytes"] >= safe_cap or len(items) == 1:
            batches.append([it])
            batch_sizes.append(it["size_bytes"])
            batch_sigs.append(set(it["sigs"]))
            continue
        best_idx = -1
        best_overlap = -1
        for bi, bsz in enumerate(batch_sizes):
            if len(batches[bi]) == 1 and batches[bi][0]["size_bytes"] >= safe_cap:
                continue
            if bsz + it["size_bytes"] <= safe_cap:
                overlap = len(batch_sigs[bi] & it["sigs"])
                if overlap > best_overlap:
                    best_overlap = overlap
                    best_idx = bi
        if best_idx >= 0:
            batches[best_idx].append(it)
            batch_sizes[best_idx] += it["size_bytes"]
            batch_sigs[best_idx] |= it["sigs"]
        else:
            batches.append([it])
            batch_sizes.append(it["size_bytes"])
            batch_sigs.append(set(it["sigs"]))
    return batches


def _prescan_cross_sigs(batches: list[list[dict]]) -> tuple[set[tuple[int, str]], int]:
    """Find (size, crc) signatures that appear in 2+ distinct batches."""
    sig_batches: dict[tuple[int, str], set[int]] = collections.defaultdict(set)
    sig_sizes: dict[tuple[int, str], int] = {}
    for bi, batch in enumerate(batches):
        for it in batch:
            for sz, crc in it["sigs"]:
                sig_batches[(sz, crc)].add(bi)
                sig_sizes[(sz, crc)] = sz
    cross = {sig for sig, bset in sig_batches.items() if len(bset) > 1}
    est_bytes = sum(sig_sizes[sig] * (len(sig_batches[sig]) - 1) for sig in cross)
    return cross, est_bytes


def _required_headroom(item_bytes: int) -> int:
    pad = (256 * 1024 * 1024) if item_bytes < (50 * 1024 * 1024) else (1024 * 1024 * 1024)
    return int(item_bytes * 1.10) + pad


def inspect_archive_for_repack(archive_path: str, output_dir: str = "") -> dict:
    if not os.path.isfile(archive_path):
        raise FileNotFoundError(f"Archive not found: {archive_path}")
    out_dir = os.path.abspath(output_dir) if output_dir else _default_output_dir(archive_path)
    entries = _list_entries_generic(archive_path)
    items = _safe_group_items(entries)
    total_uncomp = sum(it["size_bytes"] for it in items)
    max_item = max((it["size_bytes"] for it in items), default=0)
    drive = os.path.splitdrive(out_dir)[0] or os.path.splitdrive(os.path.abspath(archive_path))[0] or "C:"
    free_bytes = shutil.disk_usage(drive + os.sep).free

    batches = _build_adaptive_batches(items, free_bytes)
    _, prescan_dup_bytes = _prescan_cross_sigs(batches)

    can_single = free_bytes >= int(total_uncomp * 1.15) + (1536 * 1024 * 1024 if total_uncomp >= 50 * 1024 * 1024 else 256 * 1024 * 1024)
    can_stream = free_bytes >= _required_headroom(max_item)

    done_count = 0
    state_path = os.path.join(out_dir, STATE_FILE)
    if os.path.isfile(state_path):
        try:
            with open(state_path, "r", encoding="utf-8") as f:
                st = json.load(f)
            done_count = len(st.get("done", []))
        except Exception:
            done_count = 0

    return {
        "ok": True,
        "archive_path": os.path.abspath(archive_path),
        "output_dir": out_dir,
        "orig_archive_bytes": os.path.getsize(archive_path),
        "total_uncompressed_bytes": total_uncomp,
        "total_files": len(entries),
        "folder_count": len(items),
        "batch_count": len(batches),
        "prescan_dup_bytes": prescan_dup_bytes,
        "max_item_bytes": max_item,
        "free_bytes": free_bytes,
        "can_single_solid": can_single,
        "can_streaming_per_folder": can_stream,
        "recommended_mode": "single_streaming",
        "resumable_done_count": done_count,
        "items": [{"name": it["name"], "size_bytes": it["size_bytes"], "file_count": it["file_count"]} for it in items],
    }


def _save_state_atomic(state_path: str, state: dict) -> None:
    tmp = state_path + ".tmp"
    with open(tmp, "w", encoding="utf-8") as f:
        json.dump(state, f, indent=2)
    os.replace(tmp, state_path)


def _sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            buf = f.read(1024 * 1024)
            if not buf:
                break
            h.update(buf)
    return h.hexdigest()


def _extract_subset(archive_path: str, stage_dir: str, item: dict, cancel_check: Optional[Callable[[], bool]] = None) -> None:
    low = archive_path.lower()
    if low.endswith(".zip"):
        want = set(item["entries"])
        with zipfile.ZipFile(archive_path, "r") as zf:
            for name in want:
                if cancel_check and cancel_check():
                    raise RuntimeError("Cancelled")
                zf.extract(name, stage_dir)
        return
    if low.endswith(".tar") or low.endswith(".tgz") or ".tar." in os.path.basename(low):
        want = set(item["entries"])
        with tarfile.open(archive_path, "r:*") as tf:
            for m in tf.getmembers():
                if cancel_check and cancel_check():
                    raise RuntimeError("Cancelled")
                if m.name.replace("\\", "/") in want:
                    tf.extract(m, stage_dir)
        return
    if low.endswith(".prism"):
        prism.extract_many(archive_path, stage_dir, item["entries"], check=True)
        return

    sz_exe = find_7z_exe()
    if not sz_exe:
        raise RuntimeError("7z executable not found")
    if item["is_root_files"]:
        list_file = os.path.join(stage_dir, ".prism_extract_list.txt")
        with open(list_file, "w", encoding="utf-8") as lf:
            lf.write("\n".join(item["entries"]))
        cmd = [sz_exe, "x", "-y", "-r-", f"-o{stage_dir}", archive_path, f"@{list_file}"]
    else:
        cmd = [sz_exe, "x", "-y", f"-o{stage_dir}", archive_path, f"{item['name']}/*", item["name"]]
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True, creationflags=_NO_WINDOW)
    try:
        while proc.poll() is None:
            if cancel_check and cancel_check():
                proc.terminate()
                proc.kill()
                raise RuntimeError("Cancelled")
            time.sleep(0.15)
        if proc.returncode != 0:
            err = (proc.stderr.read() if proc.stderr else "") or f"7z extract failed (rc={proc.returncode})"
            raise RuntimeError(err.strip())
    finally:
        if item["is_root_files"]:
            lf_p = os.path.join(stage_dir, ".prism_extract_list.txt")
            if os.path.exists(lf_p):
                try:
                    os.remove(lf_p)
                except OSError:
                    pass


class _OverallRepackProgress:
    """Tracks both overall repack progress/ETA and current-step progress/ETA."""

    def __init__(self, total_bytes: int, has_media_opt: bool, t0: float, stats_cb: Optional[Callable[[dict], None]]):
        self.total_bytes = max(1, int(total_bytes))
        self.has_media_opt = bool(has_media_opt)
        self.t0 = t0
        self.stats_cb = stats_cb
        self.completed_bytes = 0
        self.batch_bytes = 0
        self.batch_idx = 0
        self.num_batches = 1
        self.step_t0 = t0
        self._ewma_bps = 0.0

    def begin_batch(self, bi: int, num_batches: int, batch_bytes: int) -> None:
        self.batch_idx = bi
        self.num_batches = max(1, num_batches)
        self.batch_bytes = max(0, int(batch_bytes))
        self.step_t0 = time.perf_counter()

    def finish_batch(self) -> None:
        self.completed_bytes = min(self.total_bytes, self.completed_bytes + self.batch_bytes)

    def emit(self, phase: str, phase_pct: float, msg: str, step_eta: float = 0.0, out_bytes: int = 0) -> None:
        if not self.stats_cb:
            return
        p = max(0.0, min(1.0, phase_pct / 100.0))
        if self.has_media_opt:
            bounds = {"extract": (0.0, 0.10), "media": (0.10, 0.35), "pack": (0.35, 1.00)}
        else:
            bounds = {"extract": (0.0, 0.10), "pack": (0.10, 1.00)}
        lo, hi = bounds.get(phase, (0.0, 1.0))
        batch_frac = lo + (hi - lo) * p
        overall_done = min(self.total_bytes, self.completed_bytes + int(self.batch_bytes * batch_frac))
        now = time.perf_counter()
        total_elapsed = max(0.01, now - self.t0)
        step_elapsed = max(0.01, now - self.step_t0)
        inst_bps = overall_done / total_elapsed
        if total_elapsed >= 3.0 and inst_bps > 0:
            self._ewma_bps = inst_bps if self._ewma_bps <= 0 else (0.3 * inst_bps + 0.7 * self._ewma_bps)
        eff_bps = self._ewma_bps if self._ewma_bps > 0 else inst_bps
        total_eta = ((self.total_bytes - overall_done) / eff_bps) if (eff_bps > 0 and overall_done >= self.total_bytes * 0.01) else 0.0
        pct = min(99, int(overall_done / self.total_bytes * 100))
        self.stats_cb({
            "pct": pct,
            "orig_bytes": self.total_bytes,
            "processed_bytes": overall_done,
            "out_bytes": out_bytes,
            "elapsed": round(total_elapsed, 2),
            "total_elapsed": round(total_elapsed, 2),
            "speed_bps": eff_bps,
            "eta_sec": round(total_eta, 1),
            "total_eta_sec": round(total_eta, 1),
            "step_elapsed": round(step_elapsed, 2),
            "step_eta_sec": round(max(0.0, step_eta), 1),
            "step_pct": int(max(0, min(100, phase_pct))),
            "msg": f"Batch {self.batch_idx}/{self.num_batches} \u00b7 {msg}",
        })


def repack_archive_streaming(
    archive_path: str,
    output_dir: str = "",
    mode: str = "single_streaming",
    level: int = 5,
    image_mode: str = "off",
    video_mode: str = "off",
    orig_policy: str = "keep",
    stats_cb: Optional[Callable[[dict], None]] = None,
    cancel_check: Optional[Callable[[], bool]] = None,
    log_cb: Optional[Callable[[str], None]] = None,
    _batch_cap_override: Optional[int] = None,
    threads: int = 0,
    audio_mode: str = "off",
    enable_ptns: bool = True,
) -> dict:
    """Crash-safe, resumable, low-storage streaming recompression of an archive into PRISM."""
    ap = os.path.abspath(archive_path)
    out_dir = os.path.abspath(output_dir) if output_dir else _default_output_dir(ap)
    os.makedirs(out_dir, exist_ok=True)

    for fn in os.listdir(out_dir):
        fp = os.path.join(out_dir, fn)
        if fn.endswith(".prism.tmp") and os.path.isfile(fp):
            try:
                os.remove(fp)
            except OSError:
                pass
        elif fn.startswith(".prism_repack_stage_") and os.path.isdir(fp):
            shutil.rmtree(fp, ignore_errors=True)

    entries = _list_entries_generic(ap)
    items = _safe_group_items(entries)
    state_path = os.path.join(out_dir, STATE_FILE)
    total_bytes = sum(it["size_bytes"] for it in items)
    t0 = time.perf_counter()

    if mode == "single_streaming":
        stem = os.path.splitext(os.path.basename(ap))[0]
        if stem.lower().endswith(".tar"):
            stem = stem[:-4]
        final_single = os.path.join(out_dir, f"{stem}.prism")
        building_path = final_single + ".building"

        drive = os.path.splitdrive(out_dir)[0] or "C:"
        free_init = shutil.disk_usage(drive + os.sep).free

        state = {
            "archive": ap, "mode": mode, "done": [], "written_offset": 40,
            "part_count": 0, "orig_size": 0, "seen_sha256": {}, "dedup_links": [],
        }
        if os.path.isfile(state_path) and os.path.isfile(building_path):
            try:
                with open(state_path, "r", encoding="utf-8") as f:
                    loaded = json.load(f)
                if loaded.get("archive") == ap and loaded.get("mode") == mode:
                    state = loaded
            except Exception:
                pass
        else:
            with open(building_path, "wb") as bf:
                bf.write(b"\x00" * 40)

        done_set = set(state.get("done", []))
        done_folders: set[str] = set()
        for dk in done_set:
            done_folders.update(dk.split("+"))

        remaining_items = [it for it in items if it["name"] not in done_folders]
        batches = _build_adaptive_batches(remaining_items, free_init, batch_cap_override=_batch_cap_override)
        all_for_prescan = [[it] for it in items if it["name"] in done_folders] + batches
        cross_sigs, _ = _prescan_cross_sigs(all_for_prescan)

        written_offset = int(state.get("written_offset", 40))
        part_count = int(state.get("part_count", 0))
        sum_orig_size = int(state.get("orig_size", 0))
        seen_sha256: dict[str, str] = dict(state.get("seen_sha256", {}))
        dedup_links: list[list] = list(state.get("dedup_links", []))
        with open(building_path, "r+b") as bf:
            bf.truncate(written_offset)

        processed_so_far = sum(it["size_bytes"] for it in items if it["name"] in done_folders)
        prog = _OverallRepackProgress(total_bytes, (image_mode != "off" or video_mode != "off" or audio_mode != "off"), t0, stats_cb)
        prog.completed_bytes = processed_so_far
        for bi, batch in enumerate(batches, 1):
            if cancel_check and cancel_check():
                raise RuntimeError("Cancelled")
            batch_key = "+".join(it["name"] for it in batch)
            batch_bytes = sum(it["size_bytes"] for it in batch)
            if batch_key in done_set:
                if log_cb:
                    log_cb(f"[{bi}/{len(batches)}] Resumed batch ({len(batch)} folders)")
                continue
            prog.begin_batch(bi, len(batches), batch_bytes)

            free_b = shutil.disk_usage(drive + os.sep).free
            req_b = _required_headroom(batch_bytes)
            if free_b < req_b:
                raise RuntimeError(
                    f"Insufficient disk space for batch {bi} ({batch_bytes/1048576:.1f} MB): "
                    f"need {req_b/1073741824:.2f} GiB free, have {free_b/1073741824:.2f} GiB"
                )

            stage_dir = tempfile.mkdtemp(prefix=".prism_repack_stage_", dir=out_dir)
            part_tmp = os.path.join(out_dir, f".batch_{bi}.part.prism.tmp")
            try:
                if log_cb:
                    log_cb(f"[{bi}/{len(batches)}] Extracting batch ({len(batch)} folders, {batch_bytes/1048576:.1f} MB)...")
                prog.emit("extract", 0, "Extracting batch...")
                for it in batch:
                    _extract_subset(ap, stage_dir, it, cancel_check=cancel_check)
                    if cross_sigs:
                        for rel_p, sig in it["file_sigs"].items():
                            if sig in cross_sigs:
                                fp = os.path.join(stage_dir, rel_p.replace("/", os.sep))
                                if os.path.isfile(fp):
                                    sh = _sha256_file(fp)
                                    if sh in seen_sha256:
                                        dedup_links.append([rel_p, seen_sha256[sh], sig[0]])
                                        os.remove(fp)
                                    else:
                                        seen_sha256[sh] = rel_p

                if image_mode != "off" or video_mode != "off" or audio_mode != "off":
                    if log_cb:
                        log_cb(f"[{bi}/{len(batches)}] Optimizing media in-place (images={image_mode}, videos={video_mode}, audio={audio_mode})...")
                    media_opt.reencode_standalone(
                        [stage_dir], image_mode=image_mode, video_mode=video_mode,
                        output_mode="inplace", write_manifest=True, cancel_check=cancel_check,
                        audio_mode=audio_mode,
                        stats_cb=lambda st: prog.emit("media", st.get("pct", 0), st.get("msg", "Optimizing media..."), step_eta=st.get("eta_sec", 0)),
                    )

                def _on_prog(st: dict):
                    prog.emit("pack", st.get("pct", 0), st.get("msg", "Compressing..."), step_eta=st.get("eta_sec", 0), out_bytes=st.get("out_bytes", 0))

                scanner._run_prism_with_progress(stage_dir, part_tmp, level=level, orig_bytes=batch_bytes, stats_cb=_on_prog, cancel_check=cancel_check, threads=threads)
                v = prism.verify_bench(part_tmp, compute_sha256=True)
                if not v.get("ok"):
                    raise RuntimeError(f"SHA-256 verification failed for batch {bi}")
                shutil.rmtree(stage_dir, ignore_errors=True)

                pref_bytes = b""
                part_len = os.path.getsize(part_tmp)
                with open(building_path, "r+b") as bf, open(part_tmp, "rb") as pf:
                    bf.seek(written_offset)
                    bf.write(struct.pack("<H", len(pref_bytes)))
                    bf.write(pref_bytes)
                    bf.write(struct.pack("<Q", part_len))
                    while True:
                        buf = pf.read(4 * 1024 * 1024)
                        if not buf:
                            break
                        bf.write(buf)
                    written_offset = bf.tell()

                os.remove(part_tmp)
                part_count += 1
                sum_orig_size += int(v.get("orig_bytes") or batch_bytes)
                processed_so_far += batch_bytes
                prog.finish_batch()
                done_set.add(batch_key)
                state.update({
                    "done": sorted(done_set), "written_offset": written_offset,
                    "part_count": part_count, "orig_size": sum_orig_size,
                    "seen_sha256": seen_sha256, "dedup_links": dedup_links,
                })
                _save_state_atomic(state_path, state)
                if log_cb:
                    log_cb(f"[{bi}/{len(batches)}] Appended verified batch ({part_len/1048576:.1f} MB)")
            finally:
                shutil.rmtree(stage_dir, ignore_errors=True)
                if os.path.exists(part_tmp):
                    try:
                        os.remove(part_tmp)
                    except OSError:
                        pass

        if dedup_links:
            meta_stage = tempfile.mkdtemp(prefix=".prism_repack_stage_dedup_", dir=out_dir)
            meta_part = os.path.join(out_dir, ".dedup_meta.part.prism.tmp")
            try:
                tsv_path = os.path.join(meta_stage, DEDUP_MANIFEST)
                with open(tsv_path, "w", encoding="utf-8", newline="\n") as tf:
                    for dst_r, src_r, sz in dedup_links:
                        tf.write(f"{dst_r}\t{src_r}\t{sz}\n")
                prism.compress(meta_stage, meta_part, check=True, overwrite=True, embed_meta=False, level=level, threads=threads)
                v_m = prism.verify_bench(meta_part, compute_sha256=True)
                if not v_m.get("ok"):
                    raise RuntimeError("Dedup manifest part verification failed")
                part_len = os.path.getsize(meta_part)
                with open(building_path, "r+b") as bf, open(meta_part, "rb") as pf:
                    bf.seek(written_offset)
                    bf.write(struct.pack("<H", 0))
                    bf.write(struct.pack("<Q", part_len))
                    bf.write(pf.read())
                    written_offset = bf.tell()
                part_count += 1
                sum_orig_size += int(v_m.get("orig_bytes") or 0)
            finally:
                shutil.rmtree(meta_stage, ignore_errors=True)
                if os.path.exists(meta_part):
                    try:
                        os.remove(meta_part)
                    except OSError:
                        pass

        comp_size = written_offset - 36
        with open(building_path, "r+b") as bf:
            import zlib
            # Write part_count at offset 36 BEFORE computing payload CRC32!
            bf.seek(36)
            bf.write(struct.pack("<I", part_count))
            bf.seek(36)
            payload_crc = 0
            rem = comp_size
            while rem > 0:
                chunk = bf.read(min(rem, 4 * 1024 * 1024))
                if not chunk:
                    break
                payload_crc = zlib.crc32(chunk, payload_crc) & 0xFFFFFFFF
                rem -= len(chunk)
            hdr32 = struct.pack("<4sIIQQI", b"PRIS", 2, FLAG_DIR | FLAG_MULTI_PART, sum_orig_size, comp_size, payload_crc)
            hdr_crc = zlib.crc32(hdr32) & 0xFFFFFFFF
            bf.seek(0)
            bf.write(hdr32 + struct.pack("<I", hdr_crc))
        os.replace(building_path, final_single)
        v_all = prism.verify_bench(final_single, compute_sha256=True)
        if not v_all.get("ok"):
            raise RuntimeError("Final multi-part SHA-256 verification failed")
        if os.path.isfile(state_path):
            os.remove(state_path)
        if orig_policy == "recycle":
            scanner.recycle_path(ap)
        elif orig_policy == "delete":
            os.remove(ap)
        out_sz = os.path.getsize(final_single)
        dedup_bytes_saved = sum(int(x[2]) for x in dedup_links)
        if stats_cb:
            stats_cb({"pct": 100, "msg": f"Repack complete: {os.path.basename(final_single)}", "orig_bytes": total_bytes, "processed_bytes": total_bytes, "out_bytes": out_sz, "elapsed": round(time.perf_counter() - t0, 2)})
        return {
            "ok": True, "output_dir": out_dir, "archives": [final_single],
            "orig_bytes": total_bytes, "out_bytes": out_sz,
            "dedup_files_saved": len(dedup_links), "dedup_bytes_saved": dedup_bytes_saved,
        }

    # mode == "per_folder"
    state = {"archive": ap, "mode": mode, "done": []}
    if os.path.isfile(state_path):
        try:
            with open(state_path, "r", encoding="utf-8") as f:
                loaded = json.load(f)
            if loaded.get("archive") == ap and loaded.get("mode") == mode:
                state = loaded
        except Exception:
            pass
    done_set = set(state.get("done", []))
    processed_so_far = 0
    total_out_bytes = 0
    created_archives: list[str] = []

    for idx, it in enumerate(items, 1):
        if cancel_check and cancel_check():
            raise RuntimeError("Cancelled")
        final_arc = os.path.join(out_dir, f"{it['name']}.prism")
        if it["name"] in done_set and os.path.isfile(final_arc):
            processed_so_far += it["size_bytes"]
            total_out_bytes += os.path.getsize(final_arc)
            created_archives.append(final_arc)
            continue

        drive = os.path.splitdrive(out_dir)[0] or "C:"
        free_b = shutil.disk_usage(drive + os.sep).free
        req_b = _required_headroom(it["size_bytes"])
        if free_b < req_b:
            raise RuntimeError(f"Insufficient disk space for '{it['name']}': need {req_b/1073741824:.2f} GiB free, have {free_b/1073741824:.2f} GiB")

        stage_dir = tempfile.mkdtemp(prefix=".prism_repack_stage_", dir=out_dir)
        tmp_arc = final_arc + ".tmp"
        try:
            _extract_subset(ap, stage_dir, it, cancel_check=cancel_check)
            sub_path = os.path.join(stage_dir, it["name"])
            comp_src = sub_path if (not it["is_root_files"] and os.path.isdir(sub_path)) else stage_dir
            if image_mode != "off" or video_mode != "off":
                media_opt.reencode_standalone(
                    [comp_src], image_mode=image_mode, video_mode=video_mode,
                    output_mode="inplace", write_manifest=True, cancel_check=cancel_check,
                )
            scanner._run_prism_with_progress(comp_src, tmp_arc, level=level, orig_bytes=it["size_bytes"], cancel_check=cancel_check, threads=threads)
            v = prism.verify_bench(tmp_arc, compute_sha256=True)
            if not v.get("ok"):
                raise RuntimeError(f"SHA-256 verification failed for {it['name']}.prism")
            os.replace(tmp_arc, final_arc)
            total_out_bytes += os.path.getsize(final_arc)
            processed_so_far += it["size_bytes"]
            created_archives.append(final_arc)
            done_set.add(it["name"])
            state["done"] = sorted(done_set)
            _save_state_atomic(state_path, state)
        finally:
            shutil.rmtree(stage_dir, ignore_errors=True)
            if os.path.exists(tmp_arc):
                try:
                    os.remove(tmp_arc)
                except OSError:
                    pass

    if os.path.isfile(state_path):
        os.remove(state_path)
    if orig_policy == "recycle":
        scanner.recycle_path(ap)
    elif orig_policy == "delete":
        os.remove(ap)
    return {"ok": True, "output_dir": out_dir, "archives": created_archives, "orig_bytes": total_bytes, "out_bytes": total_out_bytes}
