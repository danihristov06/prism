"""Zero-dependency stdio MCP (Model Context Protocol) server for PRISM."""

import contextlib
import json
import os
import shutil
import sys
import tempfile
import time
from typing import Any, Callable

_ROOT_DIR = os.path.dirname(os.path.abspath(__file__))
if _ROOT_DIR not in sys.path:
    sys.path.insert(0, _ROOT_DIR)

import prism  # noqa: E402
from gui import media_opt, scanner  # noqa: E402

PROTOCOL_VERSION = "2024-11-05"
SERVER_INFO = {"name": "prism-mcp", "version": "1.0.0"}


def _path_size(path: str) -> int:
    if os.path.isfile(path):
        return os.path.getsize(path)
    total = 0
    for root, _, files in os.walk(path):
        for name in files:
            try:
                total += os.path.getsize(os.path.join(root, name))
            except OSError:
                pass
    return total


def _tool_prism_info(args: dict[str, Any]) -> dict[str, Any]:
    return prism.read_metadata(str(args["archive"]))


def _tool_prism_list(args: dict[str, Any]) -> dict[str, Any]:
    archive = str(args["archive"])
    flt = str(args.get("filter") or "").lower()
    limit = max(1, int(args.get("limit", 100)))
    meta, entries = prism.list_entries(archive)
    if flt:
        entries = [e for e in entries if flt in e.get("path", "").lower()]
    total = len(entries)
    shown = entries[:limit]
    return {
        "meta": meta,
        "total_entries": total,
        "shown_entries": len(shown),
        "truncated": total > limit,
        "entries": shown,
    }


def _tool_prism_compress(args: dict[str, Any]) -> dict[str, Any]:
    src = str(args["src"])
    dst = str(args["dst"])
    level = int(args.get("level", 5))
    overwrite = bool(args.get("overwrite", True))
    embed_meta = bool(args.get("embed_meta", True))
    orig_bytes = _path_size(src)
    t0 = time.perf_counter()
    res = prism.compress(
        src,
        dst,
        check=False,
        overwrite=overwrite,
        no_overwrite=not overwrite,
        embed_meta=embed_meta,
        level=level,
    )
    elapsed_s = round(time.perf_counter() - t0, 3)
    if res.returncode != 0:
        raise RuntimeError((res.stderr or res.stdout or f"prism compress failed (rc={res.returncode})").strip())
    comp_bytes = os.path.getsize(dst) if os.path.exists(dst) else 0
    ratio_pct = round((comp_bytes / orig_bytes * 100.0), 2) if orig_bytes > 0 else 0.0
    savings_pct = round(100.0 - ratio_pct, 2) if orig_bytes > 0 else 0.0
    speed_mb_s = round((orig_bytes / 1048576.0) / elapsed_s, 2) if elapsed_s > 0 else 0.0
    return {
        "ok": True,
        "src": src,
        "dst": dst,
        "level": level,
        "orig_bytes": orig_bytes,
        "comp_bytes": comp_bytes,
        "ratio_pct": ratio_pct,
        "savings_pct": savings_pct,
        "elapsed_s": elapsed_s,
        "speed_mb_s": speed_mb_s,
    }


def _tool_prism_extract(args: dict[str, Any]) -> dict[str, Any]:
    src = str(args["src"])
    dst = str(args["dst"])
    entries = args.get("entries")
    overwrite = bool(args.get("overwrite", True))
    t0 = time.perf_counter()
    if entries:
        entry_list = [str(e) for e in entries]
        res = prism.extract_many(src, dst, entry_list, check=False)
        mode = "selective"
        count = len(entry_list)
    else:
        res = prism.decompress(src, dst, check=False, overwrite=overwrite, no_overwrite=not overwrite)
        mode = "full"
        count = None
    elapsed_s = round(time.perf_counter() - t0, 3)
    if res.returncode != 0:
        raise RuntimeError((res.stderr or res.stdout or f"prism extract failed (rc={res.returncode})").strip())
    out: dict[str, Any] = {"ok": True, "src": src, "dst": dst, "mode": mode, "elapsed_s": elapsed_s}
    if count is not None:
        out["entries_count"] = count
    return out


def _tool_prism_verify(args: dict[str, Any]) -> dict[str, Any]:
    archive = str(args["archive"])
    compute_sha256 = bool(args.get("compute_sha256", True))
    res = prism.verify_bench(archive, compute_sha256=compute_sha256)
    out: dict[str, Any] = {
        "ok": res["ok"],
        "dec_ms": res["dec_ms"],
        "orig_bytes": res["orig_bytes"],
        "content_bytes": res["content_bytes"],
        "sha256": res["sha256"],
        "is_dir": res["is_dir"],
    }
    if not res["ok"]:
        out["error"] = (res.get("stderr") or res.get("stdout") or "Verify failed").strip()
    return out


def _tool_prism_benchmark(args: dict[str, Any]) -> dict[str, Any]:
    src = str(args["src"])
    if not os.path.exists(src):
        raise FileNotFoundError(f"Source not found: {src}")
    levels = [int(lv) for lv in (args.get("levels") or [5])]
    verify = bool(args.get("verify", False))
    keep_dir = args.get("keep_archive_dir")

    c_free = shutil.disk_usage("C:").free
    if c_free < 3 * 1024 ** 3:
        raise RuntimeError(f"Insufficient free space on C: ({c_free / 1024**3:.2f} GiB < 3.0 GiB)")

    orig_bytes = _path_size(src)
    base_name = os.path.basename(os.path.abspath(src).rstrip("\\/")) or "payload"
    results = []

    for lv in levels:
        if keep_dir:
            os.makedirs(str(keep_dir), exist_ok=True)
            out_arc = os.path.join(str(keep_dir), f"{base_name}_L{lv}.prism")
        else:
            fd, out_arc = tempfile.mkstemp(prefix=f"prism_bench_L{lv}_", suffix=".prism")
            os.close(fd)
            os.remove(out_arc)

        try:
            t0 = time.perf_counter()
            res = prism.compress(src, out_arc, check=False, overwrite=True, embed_meta=True, level=lv)
            elapsed_s = round(time.perf_counter() - t0, 3)
            if res.returncode != 0:
                raise RuntimeError((res.stderr or res.stdout or f"L{lv} failed").strip())
            comp_bytes = os.path.getsize(out_arc) if os.path.exists(out_arc) else 0
            ratio_pct = round((comp_bytes / orig_bytes * 100.0), 2) if orig_bytes > 0 else 0.0
            speed_mb_s = round((orig_bytes / 1048576.0) / elapsed_s, 2) if elapsed_s > 0 else 0.0
            row: dict[str, Any] = {
                "level": lv,
                "comp_bytes": comp_bytes,
                "ratio_pct": ratio_pct,
                "savings_pct": round(100.0 - ratio_pct, 2) if orig_bytes > 0 else 0.0,
                "elapsed_s": elapsed_s,
                "speed_mb_s": speed_mb_s,
            }
            if verify:
                v = prism.verify_bench(out_arc, compute_sha256=True)
                row["verify_ok"] = v["ok"]
                row["dec_ms"] = v["dec_ms"]
            if keep_dir:
                row["archive_path"] = out_arc
            results.append(row)
        finally:
            if not keep_dir and os.path.exists(out_arc):
                try:
                    os.remove(out_arc)
                except OSError:
                    pass

    return {"src": src, "orig_bytes": orig_bytes, "results": results}


def _tool_prism_scan_storage(args: dict[str, Any]) -> dict[str, Any]:
    roots = [str(r) for r in args["roots"]]
    min_size_mb = float(args.get("min_size_mb", 5))
    min_age_days = float(args.get("min_age_days", 0))
    include_media = bool(args.get("include_media", True))
    scan_folders = bool(args.get("scan_folders", True))
    include_archives = bool(args.get("include_archives", True))
    limit = max(1, int(args.get("limit", 30)))

    sc = scanner.ColdFileScanner()
    res = sc.scan(
        roots,
        min_size_mb=min_size_mb,
        min_age_days=int(min_age_days),
        include_archives=include_archives,
        scan_folders=scan_folders,
        include_media=include_media,
    )
    items = res.get("items", [])
    return {
        "summary": res.get("summary", {}),
        "notes": res.get("notes", []),
        "total_candidates": len(items),
        "shown_candidates": min(len(items), limit),
        "items": items[:limit],
    }


def _tool_prism_media_optimize(args: dict[str, Any]) -> dict[str, Any]:
    paths = [str(p) for p in args["paths"]]
    mode = str(args.get("mode", "optimize"))
    output_mode = str(args.get("output_mode", "folder"))
    output_dir = str(args.get("output_dir") or "")
    if mode == "restore":
        return media_opt.restore_standalone(
            paths,
            output_mode=output_mode,
            output_dir=output_dir,
            restore_images=bool(args.get("restore_images", True)),
            restore_videos=bool(args.get("restore_videos", False)),
        )
    return media_opt.reencode_standalone(
        paths,
        output_mode=output_mode,
        output_dir=output_dir,
        image_mode=str(args.get("image_mode", "hybrid")),
        video_mode=str(args.get("video_mode", "visual_lossless")),
    )


TOOLS: list[dict[str, Any]] = [
    {
        "name": "prism_info",
        "description": "Read PRISM archive header and optional PMET metadata in O(1).",
        "inputSchema": {
            "type": "object",
            "properties": {"archive": {"type": "string", "description": "Path to .prism archive"}},
            "required": ["archive"],
        },
    },
    {
        "name": "prism_list",
        "description": "List entries inside a .prism archive with optional substring filter and limit.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "archive": {"type": "string"},
                "filter": {"type": "string", "default": ""},
                "limit": {"type": "integer", "default": 100},
            },
            "required": ["archive"],
        },
    },
    {
        "name": "prism_compress",
        "description": "Compress a file or folder into a .prism archive and return size, ratio, and speed.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "src": {"type": "string"},
                "dst": {"type": "string"},
                "level": {"type": "integer", "minimum": 1, "maximum": 9, "default": 5},
                "overwrite": {"type": "boolean", "default": True},
                "embed_meta": {"type": "boolean", "default": True},
            },
            "required": ["src", "dst"],
        },
    },
    {
        "name": "prism_extract",
        "description": "Extract a full .prism archive or specific entries into a destination folder.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "src": {"type": "string"},
                "dst": {"type": "string"},
                "entries": {"type": "array", "items": {"type": "string"}},
                "overwrite": {"type": "boolean", "default": True},
            },
            "required": ["src", "dst"],
        },
    },
    {
        "name": "prism_verify",
        "description": "Verify .prism archive integrity and optionally compute SHA-256.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "archive": {"type": "string"},
                "compute_sha256": {"type": "boolean", "default": True},
            },
            "required": ["archive"],
        },
    },
    {
        "name": "prism_benchmark",
        "description": "Benchmark prism.exe sequentially across compression levels and clean up temp archives.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "src": {"type": "string"},
                "levels": {"type": "array", "items": {"type": "integer"}, "default": [5]},
                "verify": {"type": "boolean", "default": False},
                "keep_archive_dir": {"type": "string"},
            },
            "required": ["src"],
        },
    },
    {
        "name": "prism_scan_storage",
        "description": "Scan folders for reclaimable disk space (media re-encoding, cold files/folders, archives).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "roots": {"type": "array", "items": {"type": "string"}},
                "min_size_mb": {"type": "number", "default": 5},
                "min_age_days": {"type": "number", "default": 0},
                "include_media": {"type": "boolean", "default": True},
                "scan_folders": {"type": "boolean", "default": True},
                "include_archives": {"type": "boolean", "default": True},
                "limit": {"type": "integer", "default": 30},
            },
            "required": ["roots"],
        },
    },
    {
        "name": "prism_media_optimize",
        "description": "Losslessly re-encode or restore images (JXL/WebP) and visually lossless videos (AV1/HEVC).",
        "inputSchema": {
            "type": "object",
            "properties": {
                "paths": {"type": "array", "items": {"type": "string"}},
                "mode": {"type": "string", "enum": ["optimize", "restore"], "default": "optimize"},
                "output_mode": {"type": "string", "enum": ["folder", "inplace"], "default": "folder"},
                "output_dir": {"type": "string", "default": ""},
                "image_mode": {"type": "string", "default": "hybrid"},
                "video_mode": {"type": "string", "default": "visual_lossless"},
                "restore_images": {"type": "boolean", "default": True},
                "restore_videos": {"type": "boolean", "default": False},
            },
            "required": ["paths"],
        },
    },
]

_HANDLERS: dict[str, Callable[[dict[str, Any]], dict[str, Any]]] = {
    "prism_info": _tool_prism_info,
    "prism_list": _tool_prism_list,
    "prism_compress": _tool_prism_compress,
    "prism_extract": _tool_prism_extract,
    "prism_verify": _tool_prism_verify,
    "prism_benchmark": _tool_prism_benchmark,
    "prism_scan_storage": _tool_prism_scan_storage,
    "prism_media_optimize": _tool_prism_media_optimize,
}


def _send(payload: dict[str, Any]) -> None:
    sys.stdout.write(json.dumps(payload, separators=(",", ":"), ensure_ascii=False) + "\n")
    sys.stdout.flush()


def _handle_request(req: dict[str, Any]) -> dict[str, Any] | None:
    req_id = req.get("id")
    method = req.get("method", "")
    params = req.get("params") or {}

    if method == "notifications/initialized" or req_id is None:
        return None
    if method == "initialize":
        return {
            "jsonrpc": "2.0",
            "id": req_id,
            "result": {
                "protocolVersion": PROTOCOL_VERSION,
                "capabilities": {"tools": {}},
                "serverInfo": SERVER_INFO,
            },
        }
    if method == "ping":
        return {"jsonrpc": "2.0", "id": req_id, "result": {}}
    if method == "tools/list":
        return {"jsonrpc": "2.0", "id": req_id, "result": {"tools": TOOLS}}
    if method == "tools/call":
        name = params.get("name", "")
        arguments = params.get("arguments") or {}
        handler = _HANDLERS.get(name)
        if not handler:
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "error": {"code": -32601, "message": f"Unknown tool: {name}"},
            }
        try:
            with contextlib.redirect_stdout(sys.stderr):
                data = handler(arguments)
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": json.dumps(data, separators=(",", ":"), ensure_ascii=False)}],
                    "isError": False,
                },
            }
        except Exception as exc:
            return {
                "jsonrpc": "2.0",
                "id": req_id,
                "result": {
                    "content": [{"type": "text", "text": json.dumps({"ok": False, "error": str(exc)})}],
                    "isError": True,
                },
            }

    return {
        "jsonrpc": "2.0",
        "id": req_id,
        "error": {"code": -32601, "message": f"Method not found: {method}"},
    }


def main() -> None:
    for raw_line in sys.stdin:
        line = raw_line.strip()
        if not line:
            continue
        try:
            req = json.loads(line)
        except json.JSONDecodeError as exc:
            _send({"jsonrpc": "2.0", "id": None, "error": {"code": -32700, "message": f"Parse error: {exc}"}})
            continue
        resp = _handle_request(req)
        if resp is not None:
            _send(resp)


if __name__ == "__main__":
    main()
