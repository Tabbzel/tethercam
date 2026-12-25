"""Generates the monochrome Tethercam Mono app icon (PNG + multi-size ICO).

Usage: python scripts/make_icon.py
Requires Pillow. The output replaces windows/agent/tethercam.ico.
"""

from pathlib import Path

from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parents[1]
OUT_ICO = ROOT / "windows" / "agent" / "tethercam.ico"
OUT_PNG = ROOT / "windows" / "agent" / "tethercam-icon.png"

SCALE = 4  # supersampling for clean edges
S = 256 * SCALE
BG = (10, 10, 10, 255)
FG = (246, 246, 246, 255)
EDGE = (38, 38, 38, 255)


def px(v: float) -> int:
    return int(round(v * SCALE))


img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
d = ImageDraw.Draw(img)

# Square black tile with a thin graphite rim.
d.rectangle([px(8), px(8), px(248), px(248)], fill=BG, outline=EDGE, width=px(2))

# Camera body and the small viewfinder hump, with square corners.
d.rectangle([px(56), px(88), px(200), px(190)], fill=FG)
d.rectangle([px(96), px(68), px(164), px(110)], fill=FG)

# Lens: a dark opening with a white reflection dot inside.
cx, cy = 128, 140
for r, fill in ((42, BG), (26, FG), (12, BG)):
    d.ellipse([px(cx - r), px(cy - r), px(cx + r), px(cy + r)], fill=fill)
d.ellipse([px(cx - 9), px(cy - 9), px(cx + 3), px(cy + 3)], fill=FG)

# Flash dot.
d.ellipse([px(176 - 6), px(108 - 6), px(176 + 6), px(108 + 6)], fill=BG)

icon = img.resize((256, 256), Image.Resampling.LANCZOS)
icon.save(OUT_PNG)
icon.save(
    OUT_ICO,
    format="ICO",
    sizes=[(16, 16), (20, 20), (24, 24), (32, 32), (40, 40), (48, 48), (64, 64), (128, 128), (256, 256)],
)
print(f"Wrote {OUT_ICO} and {OUT_PNG}")
