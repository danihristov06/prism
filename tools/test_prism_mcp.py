"""End-to-end stdio integration test for PRISM MCP server."""

import json
import os
import shutil
import subprocess
import sys
import tempfile


def _rpc(proc: subprocess.Popen, req_id: int | None, method: str, params: dict | None = None) -> dict | None:
    msg: dict = {"jsonrpc": "2.0", "method": method}
    if req_id is not None:
        msg["id"] = req_id
    if params is not None:
        msg["params"] = params
    assert proc.stdin is not None and proc.stdout is not None
    proc.stdin.write(json.dumps(msg) + "\n")
    proc.stdin.flush()
    if req_id is None:
        return None
    line = proc.stdout.readline()
    assert line, "MCP server closed stdout unexpectedly"
    return json.loads(line)


def main() -> None:
    tmp = tempfile.mkdtemp(prefix="prism_mcp_test_")
    try:
        src_dir = os.path.join(tmp, "payload")
        os.makedirs(src_dir, exist_ok=True)
        with open(os.path.join(src_dir, "hello.txt"), "w", encoding="utf-8") as f:
            f.write("PRISM MCP test payload " * 200)
        arc_path = os.path.join(tmp, "payload.prism")
        ext_dir = os.path.join(tmp, "extracted")

        proc = subprocess.Popen(
            [sys.executable, "-B", "-u", r"C:\code\python\test\prism_mcp.py"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
        )
        try:
            r_init = _rpc(proc, 1, "initialize", {"protocolVersion": "2024-11-05", "capabilities": {}})
            assert r_init and r_init["result"]["serverInfo"]["name"] == "prism-mcp"
            _rpc(proc, None, "notifications/initialized", {})
            r_ping = _rpc(proc, 2, "ping", {})
            assert r_ping and r_ping["result"] == {}

            r_list_tools = _rpc(proc, 3, "tools/list", {})
            tool_names = {t["name"] for t in r_list_tools["result"]["tools"]}
            assert {"prism_info", "prism_list", "prism_compress", "prism_extract", "prism_verify", "prism_benchmark", "prism_scan_storage", "prism_media_optimize"} <= tool_names

            r_comp = _rpc(proc, 4, "tools/call", {"name": "prism_compress", "arguments": {"src": src_dir, "dst": arc_path, "level": 5}})
            comp_data = json.loads(r_comp["result"]["content"][0]["text"])
            assert comp_data["ok"] is True and comp_data["comp_bytes"] > 0

            r_info = _rpc(proc, 5, "tools/call", {"name": "prism_info", "arguments": {"archive": arc_path}})
            info_data = json.loads(r_info["result"]["content"][0]["text"])
            assert info_data["orig_bytes"] > 0

            r_entries = _rpc(proc, 6, "tools/call", {"name": "prism_list", "arguments": {"archive": arc_path}})
            entries_data = json.loads(r_entries["result"]["content"][0]["text"])
            assert entries_data["total_entries"] >= 1

            r_verify = _rpc(proc, 7, "tools/call", {"name": "prism_verify", "arguments": {"archive": arc_path, "compute_sha256": True}})
            verify_data = json.loads(r_verify["result"]["content"][0]["text"])
            assert verify_data["ok"] is True

            r_ext = _rpc(proc, 8, "tools/call", {"name": "prism_extract", "arguments": {"src": arc_path, "dst": ext_dir}})
            ext_data = json.loads(r_ext["result"]["content"][0]["text"])
            assert ext_data["ok"] is True
            assert os.path.exists(os.path.join(ext_dir, "hello.txt"))

            r_scan = _rpc(proc, 9, "tools/call", {"name": "prism_scan_storage", "arguments": {"roots": [src_dir], "min_size_mb": 0.001}})
            scan_data = json.loads(r_scan["result"]["content"][0]["text"])
            assert "summary" in scan_data and "items" in scan_data
        finally:
            if proc.stdin:
                proc.stdin.close()
            proc.wait(timeout=10)

        print("All PRISM MCP stdio protocol and tool tests PASSED!")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
