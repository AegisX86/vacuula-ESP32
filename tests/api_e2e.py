#!/usr/bin/env python3
"""
End-to-end API test against the host build and host/fake_robot.py.

Author: Aigis (P.R_Aigis), 2026

Starts vacuula_host + a simulated robot, then exercises every Gen4 route the
1.1.1 web app uses and compares results with upstream's own code:
  * GET maps/<id> and run/<id> byte-for-byte vs upstream map_utils.py
  * promote: no-go / cleaning-zone PGMs and the patched path map vs
    upstream gen4/app.py drawing code (copied below, needs Pillow + numpy)

  python3 tests/api_e2e.py <build-dir> <upstream-repo> <workdir>
"""
import base64
import importlib.util
import io
import json
import os
import signal
import socket
import subprocess
import sys
import threading
import time
import urllib.request
import zlib

BUILD, UPSTREAM, WORK = sys.argv[1:4]
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BASE = "http://127.0.0.1:18080"
os.makedirs(WORK, exist_ok=True)
FAILS = []


def check(cond, what):
    print(("  ok   " if cond else "  FAIL ") + what, flush=True)
    if not cond:
        FAILS.append(what)


def http(method, path, body=None, raw=False):
    data = None if body is None else (body if isinstance(body, bytes) else json.dumps(body).encode())
    req = urllib.request.Request(BASE + path, data=data, method=method)
    try:
        with urllib.request.urlopen(req, timeout=90) as r:
            b = r.read()
            return r.status, (b if raw else _maybe_json(b)), dict(r.headers)
    except urllib.error.HTTPError as e:
        b = e.read()
        return e.code, (b if raw else _maybe_json(b)), dict(e.headers)


def _maybe_json(b):
    try:
        return json.loads(b)
    except ValueError:
        return b.decode(errors="replace")


# ---- upstream reference code ----------------------------------------------
spec = importlib.util.spec_from_file_location("mu", os.path.join(UPSTREAM, "server/src/vacuula_server/gen4/map_utils.py"))
mu = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mu)

from PIL import Image, ImageDraw  # noqa: E402
import numpy as _np  # noqa: E402

FG_PIXEL, BG_PIXEL, LINE_WIDTH_PX = 0xFF, 0x00, 9


def up_build_pgm_bytes(img, fp):  # verbatim logic of upstream _build_pgm_bytes
    w, h = img.size
    comment = (f"# Neato metadata: origin_x={fp['origin'][0]} origin_y={fp['origin'][1]} "
               f"resolution={float(fp['resolution'])} alignment={fp['alignment']:.6f}")
    header = (b"P5\r\n" + comment.encode("ascii") + b"\r\n" + f"{w} {h}".encode("ascii") + b"\r\n" + b"65535\r")
    p8 = img.tobytes()
    p16 = bytearray(len(p8) * 2)
    p16[0::2] = p8
    p16[1::2] = p8
    return header + bytes(p16)


def up_draw(draw, b, size):
    pts = [(p[0] * size[0], p[1] * size[1]) for p in b["vertices"]]
    if b["type"] == "polyline":
        draw.line(pts, fill=FG_PIXEL, width=LINE_WIDTH_PX, joint="curve")
    elif b["type"] == "polygon":
        draw.polygon(pts, fill=FG_PIXEL, outline=FG_PIXEL)


def up_mark_targets(real_blob, cleaning, size):
    raw = zlib.decompress(real_blob)
    W, H = size
    npix = W * H
    off = len(raw) - npix
    arr = _np.frombuffer(raw[off:off + npix], dtype=_np.uint8).reshape(H, W).copy()
    changed = 0
    for b in cleaning:
        if b["type"] != "polygon" or len(b["vertices"]) < 3:
            continue
        mimg = Image.new("L", (W, H), 0)
        ImageDraw.Draw(mimg).polygon([(p[0] * W, p[1] * H) for p in b["vertices"]], fill=1, outline=1)
        t = _np.array(mimg, dtype=bool) & (arr == 6)
        changed += int(t.sum())
        arr[t] = 4
    return (raw[:off] + arr.tobytes()) if changed else raw, changed


# ---- start server + robot -----------------------------------------------------
data_dir = os.path.join(WORK, "data")
subprocess.run(["rm", "-rf", data_dir])
env = dict(os.environ, VACUULA_DATA=data_dir, HTTP_PORT="18080", GEN4_PORT="13443",
           VACUULA_CERT_DIR=os.path.join(ROOT, "certs"))
server = subprocess.Popen([os.path.join(BUILD, "vacuula_host")], cwd=ROOT, env=env,
                          stdout=open(os.path.join(WORK, "server.log"), "w"), stderr=subprocess.STDOUT)
time.sleep(1)
promote_dir = os.path.join(WORK, "promote")
subprocess.run(["rm", "-rf", promote_dir])
robot = subprocess.Popen([sys.executable, os.path.join(ROOT, "host/fake_robot.py"), "--port", "13443",
                          "--serial", "OPS9DTEST0001", "--label", "TEST0001A0001", "--maps", "--uploads", "2",
                          "--duration", "180", "--hb", "5", "--save-promote", promote_dir, "--clean-seconds", "2"],
                         cwd=ROOT, stdout=open(os.path.join(WORK, "robot.log"), "w"), stderr=subprocess.STDOUT)
SERIAL = "OPS9DTEST0001"

# collect SSE in the background
sse_global, sse_robot = [], []


def sse(path, sink):
    try:
        with urllib.request.urlopen(BASE + path, timeout=200) as r:
            for line in r:
                sink.append(line.decode())
    except Exception as e:  # noqa: BLE001
        sink.append("ERROR %s" % e)


threading.Thread(target=sse, args=("/api/events", sse_global), daemon=True).start()

try:
    print("server + robot")
    deadline = time.time() + 30
    runs = []
    while time.time() < deadline:
        st, runs, _ = http("GET", "/api/robot/%s/runs" % SERIAL)
        if st == 200 and isinstance(runs, list) and len(runs) >= 2:
            break
        time.sleep(0.5)
    check(len(runs) == 2, "robot logged in and uploaded 2 runs")

    st, robots, _ = http("GET", "/api/robots")
    check(st == 200 and robots == {SERIAL: {"type": "neato.gen4", "connected": True, "name": "gen4-TEST0001A0001",
                                             "label_serial": "TEST0001A0001"}}, "/api/robots matches upstream shape")
    st, srv, _ = http("GET", "/api/server")
    check(st == 200 and list(srv) == ["version", "min_installer_version", "gen3_port", "gen4_port", "ha_ingress",
                                      "timezone", "utc_offset_minutes"], "/api/server keys as upstream")
    threading.Thread(target=sse, args=("/api/robot/%s/connect" % SERIAL, sse_robot), daemon=True).start()

    run = runs[0]
    check(list(run) == ["id", "robot", "floorplan", "started_by", "battery_consumed", "cleaning_complete", "timing",
                        "runs"] and run["floorplan"] == run["id"], "runs list has upstream gen4__run columns")
    rid = run["id"]

    print("maps")
    st, maps, _ = http("GET", "/api/robot/%s/maps" % SERIAL)
    check(st == 200 and maps == [], "no maps in list before 'use'")
    # map files the server stored, converted by upstream
    fdir = os.path.join(data_dir, "r", SERIAL)
    up_floor = mu._parse_floor_map(os.path.join(fdir, rid + ".f"))
    up_run = mu._parse_path_map(os.path.join(fdir, rid + ".p"))
    st, body, _ = http("GET", "/api/robot/%s/run/%s" % (SERIAL, rid), raw=True)
    check(st == 200 and body == json.dumps(up_run).encode(), "run/<id> byte-identical to upstream runmap.json")
    st, body, _ = http("GET", "/api/robot/%s/maps/%s" % (SERIAL, rid), raw=True)
    want = dict(up_floor, in_maps_list=False, base=[1.25, -0.5, 90])
    check(st == 200 and body == json.dumps(want).encode(), "maps/<id> byte-identical to upstream get_map()")
    check(http("GET", "/api/robot/%s/maps/nope" % SERIAL)[:2] == (404, {"error": "Map not found"}), "unknown map 404")

    check(http("POST", "/api/robot/%s/maps/%s/use" % (SERIAL, rid))[:2] == (200, "OK"), "use -> OK")
    check(http("POST", "/api/robot/%s/maps/%s" % (SERIAL, rid), {"name": "Apartment", "enabled": True})[:2] ==
          (200, "OK"), "rename map -> OK")
    check(http("POST", "/api/robot/%s/maps/%s" % (SERIAL, rid), {"name": "x"})[:2] ==
          (400, {"error": "name and enabled are required"}), "rename without enabled -> 400")
    st, maps, _ = http("GET", "/api/robot/%s/maps" % SERIAL)
    check(st == 200 and len(maps) == 1 and maps[0]["name"] == "Apartment" and maps[0]["in_maps_list"] is True and
          list(maps[0]) == ["id", "robot", "name", "promoted", "in_maps_list", "base", "origin", "resolution",
                            "alignment", "imgsize", "created_at"] and maps[0]["resolution"] == 40.0 and
          maps[0]["origin"] == [-40000, -40000] and maps[0]["imgsize"] == [2000, 2000],
          "maps list shows the floor plan with upstream columns")

    print("boundaries")
    zones = [
        {"id": "z1", "name": "Rug", "color": "#ff0000", "type": "polygon", "function": "nogo", "enabled": True,
         "vertices": [[0.455, 0.455], [0.49, 0.452], [0.487, 0.49], [0.452, 0.487]]},
        {"id": "z2", "name": "Cables", "color": "#00ff00", "type": "polyline", "function": "nogo", "enabled": True,
         "vertices": [[0.46, 0.51], [0.5, 0.505], [0.53, 0.52], [0.545, 0.49]]},
        {"id": "z3", "name": "Kitchen", "color": "#0000ff", "type": "polygon", "function": "cleaning", "enabled": True,
         "vertices": [[0.541, 0.452], [0.598, 0.452], [0.598, 0.499], [0.541, 0.499]]},
        {"id": "z4", "name": "Off", "color": "#000000", "type": "polygon", "function": "nogo", "enabled": False,
         "vertices": [[0.1, 0.1], [0.2, 0.1], [0.2, 0.2]]},
    ]
    check(http("POST", "/api/robot/%s/maps/%s/boundaries" % (SERIAL, rid), [{"id": "x"}])[:2] ==
          (400, {"error": "not all required keys"}), "boundary with missing keys -> 400")
    check(http("POST", "/api/robot/%s/maps/%s/boundaries" % (SERIAL, rid), zones)[:2] == (200, "OK"),
          "post boundaries -> OK")
    st, got, _ = http("GET", "/api/robot/%s/maps/%s/boundaries" % (SERIAL, rid))
    want = [{"id": b["id"], "name": b["name"], "enabled": b["enabled"], "color": b["color"], "vertices": b["vertices"],
             "function": b["function"], "type": b["type"]} for b in zones]
    check(st == 200 and got == want, "get boundaries returns them in upstream key order")

    print("promote")
    st, payload, _ = http("POST", "/api/robot/%s/maps/%s/promote" % (SERIAL, rid))
    check(st == 200 and isinstance(payload, dict) and payload.get("ability") == "maps.promote_floorplan",
          "promote -> 200 with payload")
    sent = json.load(open(os.path.join(promote_dir, "promote_1.json")))
    check(list(sent) == ["ability", "rank_uuid", "rank_binary", "real_binary", "old_rank_uuid", "base", "date_created",
                         "nogo_track", "cleaning_tracks"], "robot got upstream payload keys in order")
    fp = maps[0]
    size = tuple(fp["imgsize"])
    enabled = [b for b in zones if b["enabled"]]
    nogo_img = Image.new("L", size, BG_PIXEL)
    d = ImageDraw.Draw(nogo_img)
    for b in enabled:
        if b["function"] == "nogo":
            up_draw(d, b, size)
    want_nogo = up_build_pgm_bytes(nogo_img, fp)
    got_nogo = zlib.decompress(base64.b64decode(sent["nogo_track"]["binary"]))
    check(got_nogo == want_nogo, "no-go PGM identical to upstream (%d bytes, %d painted px)" %
          (len(want_nogo), sum(1 for v in nogo_img.tobytes() if v)))
    check(len(sent["cleaning_tracks"]) == 1 and sent["cleaning_tracks"][0]["track_uuid"] == "z3", "one cleaning track")
    clean_img = Image.new("L", size, BG_PIXEL)
    up_draw(ImageDraw.Draw(clean_img), zones[2], size)
    got_clean = zlib.decompress(base64.b64decode(sent["cleaning_tracks"][0]["binary"]))
    check(got_clean == up_build_pgm_bytes(clean_img, fp), "cleaning-zone PGM identical to upstream")
    real_blob = open(os.path.join(fdir, rid + ".p"), "rb").read()
    want_real, changed = up_mark_targets(real_blob, [zones[2]], size)
    got_real = zlib.decompress(base64.b64decode(sent["real_binary"]))
    check(changed > 0 and got_real == want_real, "path map with 6->4 targets identical to upstream (%d cells)" % changed)
    check(base64.b64decode(sent["rank_binary"]) == open(os.path.join(fdir, rid + ".f"), "rb").read(),
          "floor map sent unchanged")
    check(sent["base"] == {"x": 1.25, "y": -0.5, "dir": 90} and sent["old_rank_uuid"] is None,
          "base and old_rank_uuid as upstream")
    st, maps, _ = http("GET", "/api/robot/%s/maps" % SERIAL)
    check(maps[0]["promoted"] is True, "floor plan marked promoted")

    print("demote / unuse")
    check(http("DELETE", "/api/robot/%s/maps/%s" % (SERIAL, rid))[:2] == (200, "OK"), "demote -> OK")
    st, maps, _ = http("GET", "/api/robot/%s/maps" % SERIAL)
    check(maps[0]["promoted"] is False, "floor plan no longer promoted")
    check(http("POST", "/api/robot/%s/maps/%s/unuse" % (SERIAL, rid))[:2] == (200, "OK"), "unuse -> OK")
    check(http("GET", "/api/robot/%s/maps" % SERIAL)[1] == [], "maps list empty again")

    print("restore (1.1.1)")
    check(http("PUT", "/api/robot/%s/maps/%s" % (SERIAL, rid))[:2] == (400, {"error": "Bad Request"}),
          "restore on a Gen4 robot -> 400 like upstream")
    check(http("PUT", "/api/robot/OPS00000-GEN3/maps/x")[:2] == (200, "OK"), "restore on a Gen3 serial -> OK")
    check(http("DELETE", "/api/robot/OPS00000-GEN3/maps/x")[:2] == (200, "OK"), "delete on a Gen3 serial -> OK")

    print("commands & robot")
    st, state, _ = http("POST", "/api/robot/%s/command" % SERIAL, {"ability": "state.show"})
    check(st == 200 and state["type"] == "response" and state["body"]["state"] == "idle", "state.show via command")
    st, r, _ = http("POST", "/api/robot/%s/command" % SERIAL, {"ability": "cleaning.start", "runs": [
        {"map": None, "settings": {"mode": "eco", "navigation_mode": "normal"}}]})
    check(st == 200, "cleaning.start accepted")
    check(http("POST", "/api/robot/NOPE/command", {"ability": "x"})[:2] == (404, {"error": "Robot not found"}),
          "command to unknown robot -> 404")

    print("parked commands (0.3.3)")
    command_path = "/api/robot/%s/command" % SERIAL

    def fire_commands(count, body):
        results = []
        lock = threading.Lock()

        def one():
            answer = http("POST", command_path, body)
            with lock:
                results.append(answer)
        threads = [threading.Thread(target=one) for _ in range(count)]
        started = time.time()
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        return results, time.time() - started

    # 0.3.2 gave robot commands 3 worker threads and answered the rest 503
    results, elapsed = fire_commands(10, {"ability": "debug.sleep", "seconds": 1})
    check(len(results) == 10 and all(r[0] == 200 and r[1]["body"]["slept"] == 1 for r in results),
          "10 commands at once, all answered")
    check(elapsed < 4, "...together, not one after another (%.1f s)" % elapsed)
    results, _ = fire_commands(14, {"ability": "debug.sleep", "seconds": 2})
    statuses = sorted(r[0] for r in results)
    check(statuses == [200] * 12 + [503, 503], "14 at once: 12 parked and answered, 2 told to try again")
    check(all(r[1] == {"error": "Too many commands waiting for robots, try again"} for r in results if r[0] == 503),
          "...with a clear message")
    # A command whose robot never answers waits out COMMAND_TIMEOUT_S
    # without holding up the others
    ignored = []
    ignored_thread = threading.Thread(
        target=lambda: ignored.append(http("POST", command_path, {"ability": "debug.ignore"})))
    ignored_started = time.time()
    ignored_thread.start()
    time.sleep(0.5)
    st, status_now, _ = http("GET", "/api/debug/status")
    check(st == 200 and status_now["commands_waiting"] == 1, "/api/debug/status counts the parked command")
    quick_started = time.time()
    st, state, _ = http("POST", command_path, {"ability": "state.show"})
    check(st == 200 and time.time() - quick_started < 2, "another command answers meanwhile")
    # A client that hangs up before the answer: the answer goes nowhere
    gone = socket.create_connection(("127.0.0.1", 18080))
    gone_body = json.dumps({"ability": "debug.sleep", "seconds": 1}).encode()
    gone.sendall(b"POST " + command_path.encode() + b" HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json"
                 b"\r\nContent-Length: " + str(len(gone_body)).encode() + b"\r\n\r\n" + gone_body)
    gone.close()
    time.sleep(1.5)
    check(http("POST", command_path, {"ability": "state.show"})[0] == 200, "server fine after a client hung up")
    ignored_thread.join()
    check(ignored and ignored[0][:2] == (504, {"error": "Robot did not answer in time"}),
          "unanswered command -> 504 after the timeout (%.0f s)" % (time.time() - ignored_started))
    check(http("GET", "/api/debug/status")[1]["commands_waiting"] == 0, "nothing left parked")
    check(http("POST", "/api/robot/%s" % SERIAL, {"name": "Kitchen D9"})[:2] == (200, "OK"), "rename robot")
    check(http("POST", "/api/robot/%s" % SERIAL, b"not json")[:2] == (400, {"error": "Invalid JSON body"}),
          "invalid JSON -> 400")
    time.sleep(5)  # the fake robot cleans for 2 s, then uploads run #3
    st, runs, _ = http("GET", "/api/robot/%s/runs" % SERIAL)
    check(len(runs) == 3 and runs[-1]["runs"][0]["settings"]["mode"] == "eco", "app-started clean produced run #3")

    print("web app & misc")
    st, html, h = http("GET", "/", raw=True)
    check(st == 200 and h.get("Content-Encoding") == "gzip" and b"<div id=\"root\">" in zlib.decompress(html, 31),
          "/ serves the upstream index.html (gzip)")
    st, _, h2 = http("GET", "/robot/whatever/map", raw=True)
    check(st == 200 and h2.get("ETag") == h.get("ETag"), "SPA route falls back to index.html")
    req = urllib.request.Request(BASE + "/", headers={"If-None-Match": h.get("ETag")})
    try:
        urllib.request.urlopen(req)
        check(False, "If-None-Match -> 304")
    except urllib.error.HTTPError as e:
        check(e.code == 304, "If-None-Match -> 304")
    assets = [l[1:] for l in zlib.decompress(html, 31).decode().split('"') if l.startswith("./assets/")]
    st, _, h3 = http("GET", assets[0], raw=True)
    check(st == 200 and "immutable" in h3.get("Cache-Control", ""), "hashed assets cached as immutable")
    check(http("GET", "/missing.png")[0] == 404, "missing file with suffix -> 404")
    check(http("GET", "/api/nope")[:2] == (404, {"error": "Not Found"}), "unknown API -> 404")
    st, cert, h4 = http("GET", "/api/cert", raw=True)
    check(st == 200 and b"BEGIN CERTIFICATE" in cert and "vacuula-ca.crt" in h4.get("Content-Disposition", ""),
          "/api/cert download")
    check(http("GET", "/api/log")[0] == 200, "/api/log")

    time.sleep(1)
    g = "".join(sse_global)
    r = "".join(sse_robot)
    check(g.startswith("event: robots\ndata: {") and '"Kitchen D9"' in g, "/api/events sent robot list + rename")
    check(r.startswith(": keepalive") and '"service": "peer.state"' in r and '"type": "neato.gen4"' in r,
          "/connect stream forwards robot events")
finally:
    robot.send_signal(signal.SIGTERM)
    server.send_signal(signal.SIGTERM)
    time.sleep(0.5)
    server.kill()

print("\n%d failure(s)" % len(FAILS))
sys.exit(1 if FAILS else 0)
