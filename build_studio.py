#!/usr/bin/env python3
"""Build standalone PRISM Studio Windows x64 bundle (no Python install required)."""

import hashlib
import os
import shutil
import subprocess
import sys
import zipfile

ROOT_DIR = os.path.dirname(os.path.abspath(__file__))
DIST_DIR = os.path.join(ROOT_DIR, "dist")
STUDIO_DIR = os.path.join(DIST_DIR, "PRISM-Studio")
VERSION = "v2.0.2"


def _sha256(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1048576)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def _zip_dir(src_dir: str, out_zip: str) -> None:
    if os.path.exists(out_zip):
        os.remove(out_zip)
    base_parent = os.path.dirname(src_dir)
    with zipfile.ZipFile(out_zip, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for root, _, files in os.walk(src_dir):
            for fn in files:
                full = os.path.join(root, fn)
                rel = os.path.relpath(full, base_parent)
                zf.write(full, rel)


def main() -> None:
    prism_exe = os.path.join(ROOT_DIR, "prism.exe")
    if not os.path.exists(prism_exe):
        raise FileNotFoundError("prism.exe not found in repo root. Run `python build.py` first.")

    os.makedirs(DIST_DIR, exist_ok=True)
    if os.path.exists(STUDIO_DIR):
        shutil.rmtree(STUDIO_DIR)

    sep = ";" if os.name == "nt" else ":"
    cmd = [
        sys.executable, "-m", "PyInstaller",
        "--onedir", "--windowed", "--noconfirm", "--clean",
        "--name", "PRISM-Studio",
        "--icon", os.path.join(ROOT_DIR, "gui", "assets", "prism.ico"),
        "--add-data", f"{os.path.join(ROOT_DIR, 'gui', 'ui')}{sep}gui/ui",
        "--add-data", f"{os.path.join(ROOT_DIR, 'gui', 'assets')}{sep}gui/assets",
        "--add-data", f"{os.path.join(ROOT_DIR, 'prism_benchmark_results.json')}{sep}.",
        "--hidden-import", "webview",
        "--hidden-import", "PIL",
        "--hidden-import", "prism",
        "--hidden-import", "gui.backend",
        "--hidden-import", "gui.scanner",
        "--hidden-import", "gui.media_opt",
        "--hidden-import", "gui.repacker",
        "--hidden-import", "gui.folder_sizer",
        "--hidden-import", "gui.win_integration",
        os.path.join(ROOT_DIR, "prism_gui.py"),
    ]
    print("=== Running PyInstaller for PRISM Studio ===")
    subprocess.run(cmd, cwd=ROOT_DIR, check=True)

    # Copy native CLI & docs into standalone bundle folder
    for fn in ("prism.exe", "README.md", "LICENSE"):
        src = os.path.join(ROOT_DIR, fn)
        if os.path.exists(src):
            shutil.copy2(src, os.path.join(STUDIO_DIR, fn))

    # Copy optional native media optimizers if present
    for sub in (("deps", "native_opt"), ("deps", "libjxl")):
        src_sub = os.path.join(ROOT_DIR, *sub)
        if os.path.isdir(src_sub):
            dst_sub = os.path.join(STUDIO_DIR, *sub)
            os.makedirs(dst_sub, exist_ok=True)
            for fn in os.listdir(src_sub):
                if fn.lower().endswith(".exe"):
                    shutil.copy2(os.path.join(src_sub, fn), os.path.join(dst_sub, fn))

    studio_zip = os.path.join(DIST_DIR, f"prism-studio-{VERSION}-windows-x64.zip")
    cli_zip = os.path.join(DIST_DIR, f"prism-cli-{VERSION}-windows-x64.zip")

    print(f"=== Packaging {studio_zip} ===")
    _zip_dir(STUDIO_DIR, studio_zip)

    print(f"=== Packaging {cli_zip} ===")
    if os.path.exists(cli_zip):
        os.remove(cli_zip)
    with zipfile.ZipFile(cli_zip, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for fn in ("prism.exe", "prism.py", "prism_mcp.py", "README.md", "LICENSE"):
            p = os.path.join(ROOT_DIR, fn)
            if os.path.exists(p):
                zf.write(p, fn)

    sums_path = os.path.join(DIST_DIR, "SHA256SUMS.txt")
    with open(sums_path, "w", encoding="utf-8", newline="\n") as f:
        for p, name in (
            (studio_zip, os.path.basename(studio_zip)),
            (cli_zip, os.path.basename(cli_zip)),
            (prism_exe, "prism.exe"),
        ):
            f.write(f"{_sha256(p)}  {name}\n")

    print("=== Build complete ===")
    print(open(sums_path, "r", encoding="utf-8").read().strip())


if __name__ == "__main__":
    main()
