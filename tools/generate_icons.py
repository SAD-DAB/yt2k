# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate crisp lossless yt2k icon assets (PNG, favicon, ICO, Android mipmaps).

Draws exact high-contrast geometry from the yt2k logo concept (two vivid
cyan-to-emerald arrows streaming into a bright-outlined angled console prism
with a crisp play triangle) at 4x supersampling for razor-sharp edges down to 16x16.
"""

from __future__ import annotations

from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parent.parent
ASSETS = ROOT / "assets"
MIPMAP_RES = ROOT / "android" / "app" / "src" / "main" / "res"

MIPMAP_SIZES = {
    "mipmap-mdpi": 48,
    "mipmap-hdpi": 72,
    "mipmap-xhdpi": 96,
    "mipmap-xxhdpi": 144,
    "mipmap-xxxhdpi": 192,
}


def gradient_mask(mask: Image.Image, c0: tuple[int, int, int], c1: tuple[int, int, int],
                  x0: float, x1: float) -> Image.Image:
    w, h = mask.size
    xs = np.linspace(0.0, 1.0, w, dtype=np.float32)
    t = np.clip((xs - x0 / w) / max(1e-5, (x1 - x0) / w), 0.0, 1.0)[None, :]
    arr = np.zeros((h, w, 4), dtype=np.uint8)
    for k in range(3):
        arr[:, :, k] = np.clip(c0[k] * (1.0 - t) + c1[k] * t, 0, 255).astype(np.uint8)
    arr[:, :, 3] = np.array(mask, dtype=np.uint8)
    return Image.fromarray(arr, mode="RGBA")


def draw_rounded_arrow(d: ImageDraw.ImageDraw, x_start: int, x_tip: int, y_mid: int,
                       shaft_h: int, head_w: int, head_h: int) -> None:
    r = shaft_h // 2
    shaft_end = x_tip - int(head_w * 0.18)
    # Thick rounded shaft extending deep into arrowhead to prevent any seam dot
    d.rounded_rectangle([x_start, y_mid - r, shaft_end, y_mid + r], radius=r, fill=255)
    # Bold chevron arrowhead using rounded thick strokes + filled center wedge
    sw = shaft_h
    d.polygon([
        (x_tip - head_w, y_mid - head_h),
        (x_tip, y_mid),
        (x_tip - head_w, y_mid + head_h),
        (x_tip - head_w + int(sw * 0.55), y_mid),
    ], fill=255)
    d.line([(x_tip - head_w, y_mid - head_h), (x_tip, y_mid)], fill=255, width=sw)
    d.line([(x_tip - head_w, y_mid + head_h), (x_tip, y_mid)], fill=255, width=sw)
    for px, py in [(x_tip - head_w, y_mid - head_h), (x_tip - head_w, y_mid + head_h), (x_tip, y_mid)]:
        d.ellipse([px - sw // 2, py - sw // 2, px + sw // 2, py + sw // 2], fill=255)


def render_master(size: int = 1024, rounded_bg: bool = True) -> Image.Image:
    S = size
    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    bg_d = ImageDraw.Draw(img)
    if rounded_bg:
        bg_d.rounded_rectangle([0, 0, S - 1, S - 1], radius=int(S * 0.22), fill=(11, 14, 20, 255))
    else:
        bg_d.rectangle([0, 0, S, S], fill=(11, 14, 20, 255))

    # Prism (angled wedge console silhouette) — noticeably brighter fill + bright cyan border
    prism_pts = [
        (int(S * 0.56), int(S * 0.20)),
        (int(S * 0.85), int(S * 0.20)),
        (int(S * 0.85), int(S * 0.80)),
        (int(S * 0.36), int(S * 0.80)),
    ]
    p_draw = ImageDraw.Draw(img)
    p_draw.polygon(prism_pts, fill=(30, 41, 59, 255))  # #1e293b

    # Crisp bright outline around ALL 4 edges of the prism (great contrast at 16x16!)
    edge_mask = Image.new("L", (S, S), 0)
    ed = ImageDraw.Draw(edge_mask)
    ew = int(S * 0.030)
    pts_closed = prism_pts + [prism_pts[0]]
    ed.line(pts_closed, fill=255, width=ew, joint="curve")
    for px, py in prism_pts:
        ed.ellipse([px - ew // 2, py - ew // 2, px + ew // 2, py + ew // 2], fill=255)
    img = Image.alpha_composite(img, gradient_mask(edge_mask, (34, 211, 238), (56, 189, 248), S * 0.36, S * 0.85))

    # Sharp bright cutout play triangle inside prism
    tri_pts = [
        (int(S * 0.56), int(S * 0.37)),
        (int(S * 0.77), int(S * 0.50)),
        (int(S * 0.56), int(S * 0.63)),
    ]
    tri_fill = Image.new("L", (S, S), 0)
    ImageDraw.Draw(tri_fill).polygon(tri_pts, fill=255)
    img = Image.alpha_composite(img, gradient_mask(tri_fill, (11, 14, 20), (11, 14, 20), 0, S))
    tri_edge = Image.new("L", (S, S), 0)
    td = ImageDraw.Draw(tri_edge)
    tw = int(S * 0.026)
    td.line(tri_pts + [tri_pts[0]], fill=255, width=tw, joint="curve")
    for px, py in tri_pts:
        td.ellipse([px - tw // 2, py - tw // 2, px + tw // 2, py + tw // 2], fill=255)
    img = Image.alpha_composite(img, gradient_mask(tri_edge, (34, 211, 238), (52, 211, 153), S * 0.54, S * 0.78))

    # Two bold horizontal cyan-to-emerald arrows streaming in from left
    arrow_mask = Image.new("L", (S, S), 0)
    ad = ImageDraw.Draw(arrow_mask)
    draw_rounded_arrow(
        ad,
        x_start=int(S * 0.14), x_tip=int(S * 0.46), y_mid=int(S * 0.39),
        shaft_h=int(S * 0.068), head_w=int(S * 0.085), head_h=int(S * 0.080),
    )
    draw_rounded_arrow(
        ad,
        x_start=int(S * 0.14), x_tip=int(S * 0.42), y_mid=int(S * 0.61),
        shaft_h=int(S * 0.068), head_w=int(S * 0.085), head_h=int(S * 0.080),
    )
    img = Image.alpha_composite(img, gradient_mask(arrow_mask, (6, 182, 212), (16, 185, 129), S * 0.14, S * 0.48))
    return img


def main() -> None:
    ASSETS.mkdir(parents=True, exist_ok=True)
    master = render_master(1024, rounded_bg=True)
    master_sq = render_master(1024, rounded_bg=False)

    # 1. README / branding PNG (512x512 rounded)
    master.resize((512, 512), Image.Resampling.LANCZOS).save(ASSETS / "yt2k-icon.png", optimize=True)
    # 2. Web UI favicon / header PNG (64x64 rounded, tiny ~2 KB!)
    master.resize((64, 64), Image.Resampling.LANCZOS).save(ASSETS / "yt2k-favicon.png", optimize=True)
    # 3. Windows EXE multi-size .ico
    ico_sizes = [(16, 16), (24, 24), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)]
    master.save(ASSETS / "yt2k.ico", format="ICO", sizes=ico_sizes)
    # 4. Android launcher mipmaps (square bg — OS applies circle/squircle mask cleanly!)
    for folder, px in MIPMAP_SIZES.items():
        d = MIPMAP_RES / folder
        d.mkdir(parents=True, exist_ok=True)
        master_sq.resize((px, px), Image.Resampling.LANCZOS).save(d / "ic_launcher.png", optimize=True)
    print("Generated assets/yt2k-icon.png, yt2k-favicon.png, yt2k.ico, and Android mipmaps.")


if __name__ == "__main__":
    main()
