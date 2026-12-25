#!/usr/bin/env python3
"""One-command PRISM build, test, package, git tag/push, and GitHub Release script.

Usage:
  python -B tools/release.py --version 2.0.6 --message "v2.0.6: ..." --notes-file notes.md
  python -B tools/release.py --version 2.0.6 --update-baseline --add tools/release.py
  python -B tools/release.py --version 2.0.6 --dry-run
"""

from __future__ import annotations

import argparse
import glob
import hashlib
import json
import mimetypes
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile

ROOT_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
STUDIO_DIR = os.path.join(ROOT_DIR, "studio-rs")
CARGO_TOML = os.path.join(STUDIO_DIR, "Cargo.toml")
DIST_DIR = os.path.join(ROOT_DIR, "dist")
MIN_ZIP_MTIME = time.mktime((1980, 1, 2, 0, 0, 0, 0, 0, -1))


def run(cmd: list[str], cwd: str = ROOT_DIR, check: bool = True, capture: bool = False) -> subprocess.CompletedProcess:
    print(f"+ {' '.join(cmd)}", flush=True)
    return subprocess.run(cmd, cwd=cwd, check=check, capture_output=capture, text=True)


def check_prism_studio_not_running() -> None:
    if os.name != "nt":
        return
    res = subprocess.run(
        ["tasklist", "/FI", "IMAGENAME eq prism-studio.exe", "/NH"],
        capture_output=True,
        text=True,
    )
    if "prism-studio.exe" in (res.stdout or "").lower():
        raise SystemExit(
            "ERROR: prism-studio.exe is currently running. Close PRISM Studio before releasing."
        )


def bump_cargo_version(version: str, dry_run: bool) -> bool:
    with open(CARGO_TOML, "r", encoding="utf-8") as f:
        text = f.read()

    # Replace version ONLY inside [package] section
    pkg_match = re.search(r"(?ms)^\[package\]\s*\r?\n(.*?)(?=^\[|\Z)", text)
    if not pkg_match:
        raise RuntimeError(f"Could not find [package] section in {CARGO_TOML}")
    pkg_body = pkg_match.group(1)
    ver_match = re.search(r'(?m)^version\s*=\s*"([^"]+)"', pkg_body)
    if not ver_match:
        raise RuntimeError(f"Could not find version in [package] section of {CARGO_TOML}")

    old_ver = ver_match.group(1)
    if old_ver == version:
        print(f"Cargo.toml already at version {version}")
        return False

    new_pkg_body = pkg_body[: ver_match.start()] + f'version = "{version}"' + pkg_body[ver_match.end() :]
    new_text = text[: pkg_match.start(1)] + new_pkg_body + text[pkg_match.end(1) :]
    print(f"Bumping studio-rs/Cargo.toml version: {old_ver} -> {version}")
    if not dry_run:
        with open(CARGO_TOML, "w", encoding="utf-8", newline="") as f:
            f.write(new_text)
    return True


def find_webview2_loader() -> str:
    pattern = os.path.join(
        STUDIO_DIR, "target", "release", "build", "webview2-com-sys", "*", "out", "x64", "WebView2Loader.dll"
    )
    hits = sorted(glob.glob(pattern), key=lambda p: os.path.getmtime(p), reverse=True)
    if not hits:
        raise RuntimeError(f"WebView2Loader.dll (x64) not found matching {pattern}")
    return hits[0]


def clamp_mtime(path: str) -> None:
    st = os.stat(path)
    if st.st_mtime < MIN_ZIP_MTIME:
        os.utime(path, (MIN_ZIP_MTIME, MIN_ZIP_MTIME))


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def sync_prism_exe() -> None:
    src = os.path.join(ROOT_DIR, "prism.exe")
    dst_dir = os.path.join(STUDIO_DIR, "target", "release")
    dst = os.path.join(dst_dir, "prism.exe")
    os.makedirs(dst_dir, exist_ok=True)
    shutil.copy2(src, dst)
    print(f"Synced {src} -> {dst} ({os.path.getsize(dst):,d} B)")


def package_release(version: str) -> tuple[str, list[str]]:
    rel_dir = os.path.join(DIST_DIR, f"release-v{version}")
    folder_name = f"prism-studio-v{version}-windows-x64"
    stage_dir = os.path.join(rel_dir, folder_name)
    os.makedirs(stage_dir, exist_ok=True)

    prism_exe = os.path.join(ROOT_DIR, "prism.exe")
    studio_exe = os.path.join(STUDIO_DIR, "target", "release", "prism-studio.exe")
    wv2_dll = find_webview2_loader()

    for required in (prism_exe, studio_exe, wv2_dll):
        if not os.path.isfile(required):
            raise RuntimeError(f"Missing build artifact: {required}")

    rel_prism = os.path.join(rel_dir, "prism.exe")
    shutil.copy2(prism_exe, rel_prism)
    clamp_mtime(rel_prism)

    for src in (studio_exe, prism_exe, wv2_dll):
        dst = os.path.join(stage_dir, os.path.basename(src))
        shutil.copy2(src, dst)
        clamp_mtime(dst)

    cli_zip = os.path.join(rel_dir, f"prism-cli-v{version}-windows-x64.zip")
    with zipfile.ZipFile(cli_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        zf.write(rel_prism, arcname="prism.exe")

    studio_zip = os.path.join(rel_dir, f"prism-studio-v{version}-windows-x64.zip")
    with zipfile.ZipFile(studio_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for fname in ("prism-studio.exe", "prism.exe", "WebView2Loader.dll"):
            fpath = os.path.join(stage_dir, fname)
            zf.write(fpath, arcname=f"{folder_name}/{fname}")

    checksum_targets = [rel_prism, cli_zip, studio_zip]
    sums_path = os.path.join(rel_dir, "SHA256SUMS.txt")
    lines = [f"{sha256_file(p)}  {os.path.basename(p)}" for p in checksum_targets]
    with open(sums_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")

    assets = [rel_prism, cli_zip, studio_zip, sums_path]
    print(f"Packaged release artifacts in {rel_dir}:")
    for a in assets:
        print(f"  {os.path.basename(a):42s} {os.path.getsize(a):>10,d} B")
    return rel_dir, assets


def parse_github_owner_repo() -> tuple[str, str]:
    res = subprocess.run(
        ["git", "remote", "get-url", "origin"], cwd=ROOT_DIR, capture_output=True, text=True, check=True
    )
    url = res.stdout.strip()
    m = re.search(r"github\.com[:/]([^/]+)/([^/]+?)(?:\.git)?$", url)
    if not m:
        raise RuntimeError(f"Could not parse GitHub owner/repo from origin URL: {url}")
    return m.group(1), m.group(2)


def get_github_token() -> str:
    env_tok = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")
    if env_tok:
        return env_tok.strip()
    res = subprocess.run(
        ["git", "credential", "fill"],
        cwd=ROOT_DIR,
        input="protocol=https\nhost=github.com\n\n",
        capture_output=True,
        text=True,
    )
    if res.returncode == 0:
        for line in res.stdout.splitlines():
            if line.startswith("password="):
                tok = line.split("=", 1)[1].strip()
                if tok:
                    return tok
    raise RuntimeError("No GitHub token found via GITHUB_TOKEN/GH_TOKEN or `git credential fill`.")


def gh_api_json(url: str, token: str, method: str = "GET", payload: dict | None = None) -> dict:
    data = json.dumps(payload).encode("utf-8") if payload is not None else None
    req = urllib.request.Request(url, data=data, method=method)
    req.add_header("Authorization", f"Bearer {token}")
    req.add_header("Accept", "application/vnd.github+json")
    req.add_header("X-GitHub-Api-Version", "2022-11-28")
    req.add_header("User-Agent", "prism-release-script")
    if data is not None:
        req.add_header("Content-Type", "application/json")
    with urllib.request.urlopen(req, timeout=60) as resp:
        raw = resp.read().decode("utf-8")
        return json.loads(raw) if raw else {}


def upload_release_asset(upload_url_tmpl: str, token: str, asset_path: str) -> None:
    name = os.path.basename(asset_path)
    base = upload_url_tmpl.split("{", 1)[0]
    url = f"{base}?name={urllib.parse.quote(name)}"
    ctype = mimetypes.guess_type(name)[0] or "application/octet-stream"
    if name.endswith(".exe"):
        ctype = "application/vnd.microsoft.portable-executable"
    elif name.endswith(".zip"):
        ctype = "application/zip"
    elif name.endswith(".txt"):
        ctype = "text/plain; charset=utf-8"

    with open(asset_path, "rb") as f:
        body = f.read()
    req = urllib.request.Request(url, data=body, method="POST")
    req.add_header("Authorization", f"Bearer {token}")
    req.add_header("Accept", "application/vnd.github+json")
    req.add_header("X-GitHub-Api-Version", "2022-11-28")
    req.add_header("User-Agent", "prism-release-script")
    req.add_header("Content-Type", ctype)
    with urllib.request.urlopen(req, timeout=180) as resp:
        resp.read()
    print(f"  Uploaded asset: {name} ({len(body):,d} B)")


def publish_github_release(version: str, title: str, notes: str, assets: list[str]) -> str:
    tag = f"v{version}"
    if shutil.which("gh"):
        res = subprocess.run(["gh", "release", "view", tag], cwd=ROOT_DIR, capture_output=True, text=True)
        if res.returncode == 0:
            run(["gh", "release", "upload", tag, *assets, "--clobber"])
        else:
            cmd = ["gh", "release", "create", tag, *assets, "--title", title, "--notes", notes]
            run(cmd)
        url_res = subprocess.run(
            ["gh", "release", "view", tag, "--json", "url", "-q", ".url"],
            cwd=ROOT_DIR,
            capture_output=True,
            text=True,
            check=True,
        )
        return url_res.stdout.strip()

    owner, repo = parse_github_owner_repo()
    token = get_github_token()
    api_base = f"https://api.github.com/repos/{owner}/{repo}"

    release = None
    try:
        release = gh_api_json(f"{api_base}/releases/tags/{tag}", token)
        print(f"Found existing GitHub release for {tag}")
    except urllib.error.HTTPError as e:
        if e.code != 404:
            raise

    if release is None:
        release = gh_api_json(
            f"{api_base}/releases",
            token,
            method="POST",
            payload={
                "tag_name": tag,
                "name": title,
                "body": notes,
                "draft": False,
                "prerelease": False,
            },
        )
        print(f"Created GitHub release {tag}")

    existing_assets = {a["name"]: a["id"] for a in release.get("assets", [])}
    upload_tmpl = release["upload_url"]
    for asset_path in assets:
        aname = os.path.basename(asset_path)
        if aname in existing_assets:
            req = urllib.request.Request(f"{api_base}/releases/assets/{existing_assets[aname]}", method="DELETE")
            req.add_header("Authorization", f"Bearer {token}")
            req.add_header("Accept", "application/vnd.github+json")
            req.add_header("User-Agent", "prism-release-script")
            with urllib.request.urlopen(req, timeout=30) as resp:
                resp.read()
        upload_release_asset(upload_tmpl, token, asset_path)

    return release.get("html_url", f"https://github.com/{owner}/{repo}/releases/tag/{tag}")


def main() -> None:
    ap = argparse.ArgumentParser(description="Build, test, package, push, and publish a PRISM GitHub release.")
    ap.add_argument("--version", required=True, help="Release version without leading v (e.g. 2.0.6)")
    ap.add_argument("--message", default="", help="Commit and tag message")
    ap.add_argument("--notes-file", default="", help="Path to markdown release notes")
    ap.add_argument("--add", action="append", default=[], help="Extra untracked file(s) to stage")
    ap.add_argument("--update-baseline", action="store_true", help="Pass --save-baseline to tools/full_tests.py")
    ap.add_argument("--skip-build", action="store_true", help="Skip compiling prism.exe and prism-studio.exe")
    ap.add_argument("--skip-tests", action="store_true", help="Skip running test suites")
    ap.add_argument("--no-push", action="store_true", help="Do not commit, tag, or push")
    ap.add_argument("--no-release", action="store_true", help="Do not create/upload GitHub release")
    ap.add_argument("--dry-run", action="store_true", help="Print actions without modifying anything")
    args = ap.parse_args()

    version = args.version.strip().lstrip("v")
    if not re.fullmatch(r"\d+\.\d+\.\d+(?:[-+][A-Za-z0-9._-]+)?", version):
        raise SystemExit(f"Invalid semver version: {version}")

    tag = f"v{version}"
    msg = args.message.strip() or f"{tag}: release build"
    notes = msg
    if args.notes_file:
        with open(args.notes_file, "r", encoding="utf-8") as f:
            notes = f.read().strip()

    check_prism_studio_not_running()

    if args.dry_run:
        print(f"[DRY RUN] Would release {tag} with message: {msg}")
        print(f"[DRY RUN] Extra paths to add: {args.add}")
        print(f"[DRY RUN] skip_build={args.skip_build} skip_tests={args.skip_tests} no_push={args.no_push} no_release={args.no_release}")
        bump_cargo_version(version, dry_run=True)
        return

    # 1. Bump Cargo.toml version
    bump_cargo_version(version, dry_run=False)

    # 2. Build C++ core engine
    if not args.skip_build:
        run([sys.executable, "-B", "build.py", "--skip-fetch"])
        sync_prism_exe()

    # 3. Run verification suites
    if not args.skip_tests:
        run(["node", "--check", os.path.join("gui", "ui", "app.js")])
        run(["node", os.path.join("tools", "test_ui_e2e.mjs")])
        ft_cmd = [sys.executable, "-B", os.path.join("tools", "full_tests.py")]
        if args.update_baseline:
            ft_cmd.append("--save-baseline")
        run(ft_cmd)
        run(["cargo", "test", "--release", "--manifest-path", CARGO_TOML, "--", "--test-threads=1"])

    # 4. Build Rust Studio desktop shell
    if not args.skip_build:
        run(["cargo", "build", "--release", "--manifest-path", CARGO_TOML])
        sync_prism_exe()

    # 5. Package release artifacts
    rel_dir, assets = package_release(version)

    # 6. Git commit, tag & push (tracked files + explicit --add only)
    if not args.no_push:
        run(["git", "add", "-u"])
        extras = list(args.add)
        rel_script = os.path.join("tools", "release.py")
        if os.path.isfile(os.path.join(ROOT_DIR, rel_script)) and rel_script not in extras:
            untracked = subprocess.run(
                ["git", "ls-files", "--others", "--exclude-standard", rel_script],
                cwd=ROOT_DIR,
                capture_output=True,
                text=True,
            ).stdout.strip()
            if untracked:
                extras.append(rel_script)
        for p in extras:
            run(["git", "add", p])

        staged = subprocess.run(["git", "diff", "--cached", "--quiet"], cwd=ROOT_DIR)
        if staged.returncode != 0:
            run(["git", "commit", "-m", msg])
        else:
            print("No staged changes to commit.")

        tag_exists = subprocess.run(["git", "rev-parse", "-q", "--verify", f"refs/tags/{tag}"], cwd=ROOT_DIR)
        if tag_exists.returncode != 0:
            run(["git", "tag", "-a", tag, "-m", msg])
        else:
            print(f"Tag {tag} already exists locally.")

        run(["git", "push", "origin", "main"])
        run(["git", "push", "origin", tag])

    # 7. Publish GitHub release & upload assets
    if not args.no_release:
        release_url = publish_github_release(version, msg, notes, assets)
        print(f"\nRelease published: {release_url}")
    else:
        print(f"\nPackaged locally at: {rel_dir}")


if __name__ == "__main__":
    main()
