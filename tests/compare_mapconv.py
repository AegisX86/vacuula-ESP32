#!/usr/bin/env python3
"""
Vacuula ESP32, map converter check

Author: Aigis (P.R_Aigis), 2026

Compares the C++ map converter (host/tool_mapconv) with upstream's
map_utils.py on generated maps. Needs numpy, Pillow and the upstream source.

  python3 tests/compare_mapconv.py <tool_mapconv> <upstream>/server/src/vacuula_server/gen4/map_utils.py <workdir>
"""
import importlib.util, os, random, subprocess, sys, zlib

tool, upstream, work = sys.argv[1:4]
spec = importlib.util.spec_from_file_location("mu", upstream)
mu = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mu)
os.makedirs(work, exist_ok=True)
rnd = random.Random(1234)


def pgm(w, h, maxval, pixels, meta, sep=b"\n", trailer=b""):
    bpp = 1 if maxval < 256 else 2
    body = bytes(pixels) if bpp == 1 else b"".join(v.to_bytes(2, "big") for v in pixels)
    head = b"P5" + sep + meta + sep + b"%d %d" % (w, h) + sep + b"%d" % maxval + b"\n"
    return zlib.compress(head + body + trailer, 9)


def home(w, h):
    """Rooms with walls, unknown outside, noise and the full 0..255 range."""
    px = [rnd.choice((128, 150, 200)) for _ in range(w * h)]
    rooms = [(int(w * .15), int(h * .2), int(w * .55), int(h * .7)), (int(w * .55), int(h * .3), int(w * .85), int(h * .8))]
    for x0, y0, x1, y1 in rooms:
        for y in range(y0, y1):
            for x in range(x0, x1):
                edge = x in (x0, x1 - 1) or y in (y0, y1 - 1)
                px[y * w + x] = rnd.choice((221, 240, 255)) if edge else rnd.choice((0, 10, 59, 59, 30))
    for _ in range(w * h // 50):
        px[rnd.randrange(w * h)] = rnd.randrange(256)  # includes 59/60/220/221 boundaries
    return px


def path(w, h, values):
    px = [values[0]] * (w * h)
    for _ in range(40):
        y = rnd.randrange(h)
        x0 = rnd.randrange(w // 2)
        v = rnd.choice(values[1:])
        for x in range(x0, min(w, x0 + rnd.randrange(5, w // 2))):
            for dy in range(3):
                if y + dy < h:
                    px[(y + dy) * w + x] = v
    return px


metas = [
    b"# Neato metadata: origin_x=-40000 origin_y=-40000 resolution=40 alignment=0.008727",
    b"# Neato metadata: origin_x=-20.000000 origin_y=-20.000000 resolution=0.020000 alignment=0.000000",
    b"# Neato metadata: origin_x=-1.5e3, origin_y=+007 resolution=1_000 alignment=0.1 bogus=abc x=1.0000000000000002",
    b"# no metadata here",
]
cases = []
W, H = 400, 300
for i, m in enumerate(metas):
    cases.append(("floor%d" % i, "floor", pgm(W, H, 255, home(W, H), m)))
cases.append(("floor_crlf", "floor", pgm(W, H, 255, home(W, H), metas[0], sep=b"\r\n")))
cases.append(("floor_big", "floor", pgm(2000, 2000, 255, home(2000, 2000), metas[0])))
cases.append(("floor_max100", "floor", pgm(W, H, 100, [v * 100 // 255 for v in home(W, H)], metas[0])))
cases.append(("floor_16bit", "floor", pgm(W, H, 65535, [v * 257 for v in home(W, H)], metas[0])))
cases.append(("path8", "path", pgm(W, H, 255, path(W, H, [0, 3, 4, 6, 9, 200]), metas[0])))
cases.append(("path_big", "path", pgm(2000, 2000, 255, path(2000, 2000, [0, 2, 3, 4, 5, 6]), metas[0])))
cases.append(("path16", "path", pgm(W, H, 65535, path(W, H, [0, 4, 6, 300, 65535]), metas[1])))
cases.append(("path_trailer", "path", pgm(W, H, 255, path(W, H, [0, 6]), metas[0], trailer=b"extra")))

fails = 0
for name, kind, blob in cases:
    f = os.path.join(work, name + ".pgm.nz")
    open(f, "wb").write(blob)
    if kind == "floor":
        ref = mu._parse_floor_map(f)
    else:
        ref = mu._parse_path_map(f)
    import json
    want = json.dumps(ref).encode()
    got = subprocess.run([tool, kind, f], capture_output=True).stdout
    same = got == want
    fails += not same
    print("%-14s %-5s %8d bytes  %s" % (name, kind, len(want), "IDENTICAL" if same else "DIFFERENT"))
    if not same:
        i = next((k for k in range(min(len(got), len(want))) if got[k] != want[k]), min(len(got), len(want)))
        print("   first difference at byte %d:\n   want %r\n   got  %r" % (i, want[max(0, i - 60):i + 60], got[max(0, i - 60):i + 60]))
sys.exit(1 if fails else 0)
