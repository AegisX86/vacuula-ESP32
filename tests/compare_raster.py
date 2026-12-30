#!/usr/bin/env python3
"""
Vacuula ESP32, Pillow port check

Author: Aigis (P.R_Aigis), 2026

Rasterizes random no-go lines and zones with Pillow and with the C++ port
(host/tool_raster) and requires identical pixels.

  python3 tests/compare_raster.py <tool_raster> [cases]
"""
import random, subprocess, sys
from PIL import Image, ImageDraw

tool = sys.argv[1]
n_cases = int(sys.argv[2]) if len(sys.argv) > 2 else 300
rnd = random.Random(7)
W, H = 300, 260
LINE_WIDTH_PX = 9  # upstream gen4/app.py

def rand_pts(k, spread=1.0):
    # vertices like the web app sends: fractions of the image, times imgsize
    return [(rnd.uniform(-0.05, 1.05 * spread) * W, rnd.uniform(-0.05, 1.05 * spread) * H) for _ in range(k)]

bad = 0
total_px = 0
for case in range(n_cases):
    shapes = []
    for _ in range(rnd.randint(1, 4)):
        kind = rnd.choice(["polygon", "polyline", "polyline"])
        k = rnd.randint(2, 7) if kind == "polyline" else rnd.randint(3, 8)
        pts = rand_pts(k)
        if rnd.random() < 0.3:  # axis-aligned rectangles, common for zones
            x0, y0, x1, y1 = (rnd.uniform(0, W), rnd.uniform(0, H), rnd.uniform(0, W), rnd.uniform(0, H))
            pts = [(x0, y0), (x1, y0), (x1, y1), (x0, y1)]
            kind = "polygon" if rnd.random() < 0.7 else "polyline"
        if rnd.random() < 0.2:  # repeated / integral points
            pts = [(float(int(x)), float(int(y))) for x, y in pts] + [pts[0]]
        shapes.append((kind, pts))
    img = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(img)
    spec = []
    for kind, pts in shapes:
        if kind == "polyline":
            d.line(pts, fill=0xFF, width=LINE_WIDTH_PX, joint="curve")
            spec.append("line %d " % LINE_WIDTH_PX + " ".join("%r %r" % p for p in pts))
        else:
            d.polygon(pts, fill=0xFF, outline=0xFF)
            spec.append("polygon " + " ".join("%r %r" % p for p in pts))
    want = img.tobytes()
    got = subprocess.run([tool, str(W), str(H)], input="\n".join(spec).encode(), capture_output=True).stdout
    total_px += sum(1 for b in want if b)
    if got != want:
        diff = sum(1 for a, b in zip(got, want) if a != b)
        bad += 1
        if bad <= 5:
            print("case %d: %d pixels differ\n  %s" % (case, diff, "\n  ".join(spec)))
print("%d/%d cases pixel-identical (%d painted pixels checked)" % (n_cases - bad, n_cases, total_px))
sys.exit(1 if bad else 0)
