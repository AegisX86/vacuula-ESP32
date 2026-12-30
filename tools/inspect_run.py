#!/usr/bin/env python3
"""
Vacuula ESP32, inspect one Gen4 run folder locally

Author: Aigis (P.R_Aigis), 2026

Reads a run folder of an existing Vacuula server and shows what is in it.
Nothing is sent anywhere.

    python3 inspect_run.py /path/to/uploads/maps/<serial>/<run-id> [--png]

Shows:
  * msg.json        - what the robot uploaded (maps.create), with the two big
                      base64 map blobs replaced by a short placeholder
  * *.pgm.nz        - the two maps: PGM header, Neato metadata line, size,
                      pixel value histogram, explored area
  * floormap.json / runmap.json - the structure of upstream's converted maps
                      (keys and sizes only, not the grid data)
  * --png           - also writes rank_binary.png (floor, grayscale) and
                      real_binary.png (path, one colour per value on white)
                      into ./inspect-<run-id>/, cropped to the explored area

Standard library only (json, zlib, base64), Python 3.8+.
"""
import argparse
import base64
import collections
import json
import os
import struct
import sys
import zlib

BLOB_KEYS = {"rank_binary", "real_binary", "binary"}


def human(n):
    for unit in ("B", "KB", "MB"):
        if n < 1024 or unit == "MB":
            return ("%d %s" % (n, unit)) if unit == "B" else ("%.1f %s" % (n, unit))
        n /= 1024.0


def redact(obj, path=""):
    """Replace long strings (the base64 maps) with a description."""
    if isinstance(obj, dict):
        return {k: redact(v, path + "." + k) for k, v in obj.items()}
    if isinstance(obj, list):
        if len(obj) > 50:
            return ["<list of %d items>" % len(obj)]
        return [redact(v, path) for v in obj]
    if isinstance(obj, str) and (len(obj) > 200 or path.rsplit(".", 1)[-1] in BLOB_KEYS):
        try:
            raw = base64.b64decode(obj)
            return "<base64: %s encoded, %s decoded>" % (human(len(obj)), human(len(raw)))
        except Exception:
            return "<string of %d chars>" % len(obj)
    return obj


def find_blob(obj, key):
    if isinstance(obj, dict):
        for k, v in obj.items():
            if k == key and isinstance(v, str):
                return v
            r = find_blob(v, key)
            if r:
                return r
    elif isinstance(obj, list):
        for v in obj:
            r = find_blob(v, key)
            if r:
                return r
    return None


def parse_pgm(data):
    """Return (header dict, pixel list). Handles P5 8/16-bit with # comments."""
    if data[:2] not in (b"P5", b"P2"):
        raise ValueError("not a PGM (starts with %r)" % data[:2])
    pos = 2
    tokens, comments = [], []
    while len(tokens) < 3:
        while data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            end = data.index(b"\n", pos)
            comments.append(data[pos:end].decode("utf-8", "replace"))
            pos = end + 1
            continue
        start = pos
        while not data[pos:pos + 1].isspace():
            pos += 1
        tokens.append(int(data[start:pos]))
    pos += 1  # single whitespace after maxval
    w, h, maxval = tokens
    bpp = 2 if maxval > 255 else 1
    body = data[pos:pos + w * h * bpp]
    if bpp == 1:
        pixels = list(body)
    else:
        pixels = list(struct.unpack(">%dH" % (w * h), body))
    meta = {}
    for c in comments:
        for tok in c.replace(",", " ").split():
            if "=" in tok:
                k, _, v = tok.partition("=")
                meta[k] = v
    return {"width": w, "height": h, "maxval": maxval, "bytes_per_pixel": bpp,
            "comments": comments, "metadata": meta, "pixel_bytes": len(body)}, pixels


def bbox(pixels, w, h, background):
    xs0, ys0, xs1, ys1 = w, h, -1, -1
    for y in range(h):
        row = pixels[y * w:(y + 1) * w]
        for x, v in enumerate(row):
            if v != background:
                if x < xs0: xs0 = x
                if x > xs1: xs1 = x
                if y < ys0: ys0 = y
                if y > ys1: ys1 = y
    return None if xs1 < 0 else (xs0, ys0, xs1, ys1)


def write_png(path, pixels, w, h, box, maxval, margin=20):
    x0, y0, x1, y1 = box
    x0, y0 = max(0, x0 - margin), max(0, y0 - margin)
    x1, y1 = min(w - 1, x1 + margin), min(h - 1, y1 + margin)
    cw, ch = x1 - x0 + 1, y1 - y0 + 1
    scale = 255.0 / maxval if maxval else 1.0
    raw = bytearray()
    for y in range(y0, y1 + 1):
        raw.append(0)  # filter: none
        row = pixels[y * w + x0:y * w + x1 + 1]
        raw.extend(min(255, int(v * scale)) for v in row)

    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", cw, ch, 8, 0, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)
    return cw, ch


def write_png_labels(path, pixels, w, h, box, background, margin=20):
    """Path map: every pixel value is a label, so give each one its own colour
    (background white) instead of drawing it as near-black grayscale."""
    import colorsys
    x0, y0, x1, y1 = box
    x0, y0 = max(0, x0 - margin), max(0, y0 - margin)
    x1, y1 = min(w - 1, x1 + margin), min(h - 1, y1 + margin)
    cw, ch = x1 - x0 + 1, y1 - y0 + 1
    values = sorted(set(pixels[y * w + x] for y in range(y0, y1 + 1) for x in range(x0, x1 + 1)) - {background})
    colours = {background: (255, 255, 255)}
    for i, v in enumerate(values):
        r, g, b = colorsys.hsv_to_rgb((i * 0.618034) % 1.0, 0.75, 0.85)
        colours[v] = (int(r * 255), int(g * 255), int(b * 255))
    raw = bytearray()
    for y in range(y0, y1 + 1):
        raw.append(0)
        for v in pixels[y * w + x0:y * w + x1 + 1]:
            raw.extend(colours[v])

    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)

    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", cw, ch, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)
    return cw, ch, len(values)


def describe_map(name, compressed, png_dir=None, is_floor=True):
    print("\n== %s: %s compressed" % (name, human(len(compressed))))
    raw = zlib.decompress(compressed)
    hdr, px = parse_pgm(raw)
    w, h = hdr["width"], hdr["height"]
    print("   PGM %dx%d, maxval %d (%d-bit), %s uncompressed" % (
        w, h, hdr["maxval"], 8 * hdr["bytes_per_pixel"], human(len(raw))))
    for c in hdr["comments"]:
        print("   comment: %s" % c)
    counts = collections.Counter(px)
    background = counts.most_common(1)[0][0]
    print("   %d distinct pixel values; most common:" % len(counts))
    for v, n in counts.most_common(8):
        label = ""
        if is_floor:
            label = "free" if v < 60 else ("wall" if v > 220 else "unknown")
            label = "  (%s by upstream's thresholds)" % label
        print("     %5d  x %8d  (%.1f%%)%s" % (v, n, 100.0 * n / len(px), label))
    box = bbox(px, w, h, background)
    if box:
        x0, y0, x1, y1 = box
        res = float(hdr["metadata"].get("resolution", 0) or 0)
        size = ""
        if res:
            size = ", about %.1f m x %.1f m" % ((x1 - x0 + 1) * res, (y1 - y0 + 1) * res)
        print("   non-background area: x %d..%d, y %d..%d (%dx%d px%s)" % (
            x0, x1, y0, y1, x1 - x0 + 1, y1 - y0 + 1, size))
        if png_dir:
            out = os.path.join(png_dir, name.split(".")[0] + ".png")
            if is_floor:
                cw, ch = write_png(out, px, w, h, box, hdr["maxval"])
                print("   wrote %s (%dx%d, cropped)" % (out, cw, ch))
            else:
                cw, ch, n = write_png_labels(out, px, w, h, box, background)
                print("   wrote %s (%dx%d, cropped, %d path values in colour on white)" % (out, cw, ch, n))
    else:
        print("   map is blank (all %d)" % background)


def describe_converted(path):
    with open(path) as f:
        data = json.load(f)
    print("\n== %s: %s" % (os.path.basename(path), human(os.path.getsize(path))))

    def walk(o, indent="   ", depth=0):
        if isinstance(o, dict):
            for k, v in o.items():
                if isinstance(v, (dict, list)) and depth < 2:
                    kind = "object" if isinstance(v, dict) else "list of %d" % len(v)
                    print("%s%s: %s" % (indent, k, kind))
                    if isinstance(v, dict) or (v and isinstance(v[0], dict) and len(v) < 20):
                        walk(v if isinstance(v, dict) else v[0], indent + "  ", depth + 1)
                elif isinstance(v, list):
                    print("%s%s: list of %d" % (indent, k, len(v)))
                else:
                    s = json.dumps(v)
                    print("%s%s: %s" % (indent, k, s if len(s) < 80 else s[:77] + "..."))
    walk(data)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir")
    ap.add_argument("--png", action="store_true", help="write cropped PNGs of both maps")
    ap.add_argument("--full-msg", action="store_true", help="print msg.json without collapsing long lists")
    a = ap.parse_args()

    d = a.run_dir.rstrip("/")
    run_id = os.path.basename(d)
    png_dir = None
    if a.png:
        png_dir = os.path.abspath("inspect-" + run_id)
        os.makedirs(png_dir, exist_ok=True)

    print("Run folder: %s" % d)
    for name in sorted(os.listdir(d)):
        print("   %-22s %s" % (name, human(os.path.getsize(os.path.join(d, name)))))

    msg = None
    mp = os.path.join(d, "msg.json")
    if os.path.exists(mp):
        with open(mp) as f:
            msg = json.load(f)
        print("\n== msg.json (the robot's maps.create upload, map blobs collapsed)")
        shown = redact(msg) if not a.full_msg else redact(msg, "")
        print(json.dumps(shown, indent=2))

    for name, key, is_floor in (("rank_binary.pgm.nz", "rank_binary", True), ("real_binary.pgm.nz", "real_binary", False)):
        p = os.path.join(d, name)
        blob = None
        if os.path.exists(p):
            with open(p, "rb") as f:
                blob = f.read()
        elif msg is not None:
            b64 = find_blob(msg, key)
            blob = base64.b64decode(b64) if b64 else None
        if blob is None:
            print("\n== %s: not found" % name)
            continue
        if msg is not None:
            b64 = find_blob(msg, key)
            if b64 is not None:
                same = base64.b64decode(b64) == blob
                print("\n(%s %s the copy inside msg.json)" % (name, "matches" if same else "DIFFERS FROM"))
        try:
            describe_map(name, blob, png_dir, is_floor)
        except Exception as e:  # noqa: BLE001
            print("   could not parse: %s" % e)

    for name in ("floormap.json", "runmap.json"):
        p = os.path.join(d, name)
        if os.path.exists(p):
            describe_converted(p)


if __name__ == "__main__":
    main()
