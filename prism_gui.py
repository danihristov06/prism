#!/usr/bin/env python3
"""PRISM Studio Desktop GUI entrypoint (pywebview)."""

import os
import sys
import webview

from gui.backend import PrismStudioAPI


def _parse_startup_args(argv: list[str]) -> tuple[str | None, str | None]:
    if len(argv) >= 3 and argv[1] == "--pack" and os.path.exists(argv[2]):
        return None, os.path.abspath(argv[2])
    if len(argv) >= 2 and os.path.exists(argv[1]):
        arg = os.path.abspath(argv[1])
        if arg.lower().endswith(".prism"):
            return arg, None
    return None, None


def main():
    if os.name == "nt":
        extra_flags = (
            "--disable-background-timer-throttling "
            "--disable-backgrounding-occluded-windows "
            "--disable-renderer-backgrounding "
            "--disable-gpu "
            "--disable-gpu-compositing"
        )
        prev_flags = os.environ.get("WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", "").strip()
        os.environ["WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS"] = f"{prev_flags} {extra_flags}".strip()

    open_path, pack_path = _parse_startup_args(sys.argv)
    api = PrismStudioAPI(initial_open_path=open_path, initial_pack_path=pack_path)
    base_dir = getattr(sys, "_MEIPASS", os.path.dirname(os.path.abspath(__file__)))
    ui_html = os.path.join(base_dir, "gui", "ui", "index.html")
    if not os.path.exists(ui_html):
        ui_html = os.path.join(os.path.dirname(sys.executable), "gui", "ui", "index.html")
    window = webview.create_window(
        "PRISM Studio",
        url=ui_html,
        js_api=api,
        width=1220,
        height=780,
        min_size=(980, 640),
    )
    api._attach_window(window)
    window.events.closed += api._cleanup
    webview.start(debug=False)


if __name__ == "__main__":
    main()
