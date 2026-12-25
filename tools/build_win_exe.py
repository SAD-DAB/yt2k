# SPDX-License-Identifier: GPL-3.0-or-later
"""Build portable single-file dist/yt2k-sender.exe using PyInstaller.

Usage (Windows, inside .venv with pyinstaller + pystray + pillow installed):
  .venv\\Scripts\\python.exe tools\\build_win_exe.py
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build" / "win-exe"
DIST = ROOT / "dist"
ICO_PATH = BUILD / "yt2k.ico"


def generate_ico() -> Path:
    src_ico = ROOT / "assets" / "yt2k.ico"
    if src_ico.is_file():
        return src_ico
    BUILD.mkdir(parents=True, exist_ok=True)
    base = Image.new("RGBA", (256, 256), (0, 0, 0, 0))
    d = ImageDraw.Draw(base)
    d.rounded_rectangle([12, 12, 244, 244], radius=60, fill=(11, 14, 20, 255), outline=(6, 182, 212, 255), width=18)
    d.ellipse([76, 76, 180, 180], fill=(52, 211, 153, 255))
    base.save(ICO_PATH, format="ICO", sizes=[(16, 16), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])
    return ICO_PATH


def main() -> int:
    ico = generate_ico()
    DIST.mkdir(parents=True, exist_ok=True)
    cmd = [
        sys.executable, "-m", "PyInstaller",
        "--noconfirm",
        "--clean",
        "--onefile",
        "--noconsole",
        "--name", "yt2k-sender",
        "--icon", str(ico),
        "--distpath", str(DIST),
        "--workpath", str(BUILD / "work"),
        "--specpath", str(BUILD),
        "--paths", str(ROOT / "sender"),
        "--hidden-import", "pystray._win32",
        "--hidden-import", "pyaudiowpatch",
        "--hidden-import", "audio_convert",
        "--hidden-import", "sender",
        "--add-data", f"{ROOT / 'assets' / 'yt2k-favicon.png'};assets",
        str(ROOT / "sender" / "tray_app.py"),
    ]
    print("Running:", " ".join(cmd))
    res = subprocess.run(cmd, cwd=str(ROOT))
    if res.returncode == 0:
        exe = DIST / "yt2k-sender.exe"
        print(f"BUILT OK: {exe} ({exe.stat().st_size:,} bytes)")
    return res.returncode


if __name__ == "__main__":
    raise SystemExit(main())
