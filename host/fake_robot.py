#!/usr/bin/env python3
"""
Simulated Gen4 robot (D9-ish) for testing the server without hardware.

Author: Aigis (P.R_Aigis), 2026

Speaks the same framing as upstream gen4/init.py: TLS, 4-byte big-endian
length prefix, JSON bodies, 0x06 heartbeats. Verifies the server certificate
against certs/cert.pem with SNI orbital.neatocloud.com, like a robot set up by
the Vacuula installer would.

Behaviour:
  * answers info.robot, state.show, cleaning.*, scheduling.*, settings.*,
    utilities.find_me, navigation.return_to_base
  * sends peer.state events when its state changes
  * cleaning.start -> "cleans" for --clean-seconds, then uploads the run
    (maps.create) with a 2000x2000 apartment-like map
  * maps.promote_floorplan / demote_floorplan -> 200 (payload saved with
    --save-promote DIR for checking)

  python3 host/fake_robot.py --serial TESTD9 --maps      # upload one run right away
"""
import argparse
import base64
import copy
import hashlib
import json
import os
import random
import socket
import ssl
import struct
import threading
import time
import uuid
import zlib


def log(serial, msg):
    print("[fake %s] %s" % (serial, msg), flush=True)


IDLE_STATE = {
    "state": "idle",
    "action": "invalid",
    "errors": None,
    "available_commands": {"start": True, "cancel": False, "pause": False, "resume": False, "return_to_base": False},
    "details": {"is_charging": False, "is_docked": True, "charge": 87, "base_type": "standard",
                "is_quickboost": False, "quickboost_estimate": 0},
    "cleaning_center": {"base_error": None, "bag_status": "bag_ok", "is_extracting": False},
    "autonomy_states": {"started_on_base": True, "active_cleaning_after_suspended": 0, "active_cleaning_session": 0,
                        "cleaning_start": 0, "docking": 0, "docking_for_suspended": 0, "docking_successful": 0,
                        "docking_successful_suspended": 0, "docking_verify_base": 0, "suspended_charging_start": 0,
                        "undocking": 0, "undocking_after_suspended": 0},
}

FLOOR_META = b"# Neato metadata: origin_x=-40000 origin_y=-40000 resolution=40 alignment=0.008727"


def apartment_maps(seed, size=2000):
    """Floor (rank) and path (real) maps shaped like a small apartment."""
    rnd = random.Random(seed)
    floor = bytearray([128]) * (size * size)  # unknown
    path = bytearray([0]) * (size * size)
    rooms = [(900, 900, 1080, 1060), (1080, 900, 1200, 1000), (1000, 1060, 1120, 1150)]
    for x0, y0, x1, y1 in rooms:
        for y in range(y0, y1):
            row = y * size
            floor[row + x0:row + x1] = bytes([rnd.choice((0, 5, 10)) for _ in range(x1 - x0)])
    for x0, y0, x1, y1 in rooms:  # walls
        for x in range(x0 - 2, x1 + 2):
            for y in (y0 - 2, y0 - 1, y1, y1 + 1):
                floor[y * size + x] = 255
        for y in range(y0 - 2, y1 + 2):
            for x in (x0 - 2, x0 - 1, x1, x1 + 1):
                floor[y * size + x] = 255
    for (x0, y0, x1, y1) in rooms:  # lanes
        for y in range(y0 + 4, y1 - 4, 8):
            for x in range(x0 + 2, x1 - 2):
                for dy in range(5):
                    path[(y + dy) * size + x] = rnd.choice((3, 6, 6, 6))
    for _ in range(300):  # LIDAR speckle
        floor[rnd.randrange(size * size)] = rnd.choice((255, 200, 30))

    def wrap(meta, px):
        return zlib.compress(b"P5\n" + meta + b"\n%d %d\n255\n" % (size, size) + bytes(px), 9)
    return wrap(FLOOR_META, floor), wrap(FLOOR_META, path)


class Robot:
    def __init__(self, a):
        self.a = a
        self.lock = threading.Lock()
        self.pending = {}
        self.stop = threading.Event()
        self.stats = {"server_heartbeats": 0, "commands": 0, "promotes": 0, "demotes": 0}
        self.state = copy.deepcopy(IDLE_STATE)
        self.schedule = {"enabled": True, "events": []}
        self.uploads = 0

    # ---- framing ----
    def send_raw(self, body: bytes):
        with self.lock:
            self.sock.sendall(struct.pack(">I", len(body)) + body)

    def send_json(self, obj):
        self.send_raw(json.dumps(obj).encode())

    def recv_exact(self, n):
        buf = b""
        while len(buf) < n:
            try:
                chunk = self.sock.recv(n - len(buf))
            except (BlockingIOError, ssl.SSLWantReadError):
                # Python's TLS socket can report "try again" when another
                # thread is writing at the same moment; it isn't an error.
                time.sleep(0.01)
                continue
            if not chunk:
                return None
            buf += chunk
        return buf

    def recv_packet(self):
        hdr = self.recv_exact(4)
        if hdr is None:
            return None
        (n,) = struct.unpack(">I", hdr)
        return self.recv_exact(n) if n else b""

    # ---- behaviour ----
    def connect(self):
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.load_verify_locations(self.a.cafile)
        if self.a.tls12:
            ctx.maximum_version = ssl.TLSVersion.TLSv1_2
        raw = socket.create_connection((self.a.host, self.a.port), timeout=60)
        self.sock = ctx.wrap_socket(raw, server_hostname="orbital.neatocloud.com")
        log(self.a.serial, "TLS %s %s" % (self.sock.version(), self.sock.cipher()[0]))

    def reply(self, msg, code, body):
        self.send_json({"type": "response", "id": msg["id"], "code": code, "body": body})

    def event_state(self):
        self.send_json({"type": "event", "id": str(uuid.uuid4()), "to": {"service": "peer.state"},
                        "body": self.state})

    def set_state(self, state, action, **cmds):
        self.state["state"] = state
        self.state["action"] = action
        self.state["details"]["is_docked"] = state == "idle"
        for k in self.state["available_commands"]:
            self.state["available_commands"][k] = cmds.get(k, False)
        self.event_state()

    def clean_cycle(self, settings):
        self.set_state("busy", "cleaning", pause=True, cancel=True, return_to_base=True)
        time.sleep(self.a.clean_seconds)
        if self.state["state"] == "busy":
            self.set_state("idle", "invalid", start=True)
            self.upload_maps(settings)

    def handle_request(self, msg):
        body = msg.get("body", {})
        ability = body.get("ability")
        self.stats["commands"] += 1
        log(self.a.serial, "server asks: %s" % ability)
        if ability == "info.robot":
            self.reply(msg, 200, {"serial_number": self.a.label, "model": "D9", "firmware": "4.5.3-fake"})
        elif ability == "state.show":
            self.reply(msg, 200, self.state)
        elif ability == "cleaning.start":
            runs = body.get("runs") or [{}]
            self.reply(msg, 200, {})
            threading.Thread(target=self.clean_cycle, args=(runs[0].get("settings"),), daemon=True).start()
        elif ability == "cleaning.pause":
            self.reply(msg, 200, {})
            self.set_state("paused", "cleaning", resume=True, cancel=True, return_to_base=True)
        elif ability == "cleaning.resume":
            self.reply(msg, 200, {})
            self.set_state("busy", "cleaning", pause=True, cancel=True, return_to_base=True)
        elif ability in ("cleaning.cancel", "navigation.return_to_base"):
            self.reply(msg, 200, {})
            self.set_state("idle", "invalid", start=True)
        elif ability == "cleaning.show":
            self.reply(msg, 200, {"started_by": "app", "floorplan_uuid": None, "cleaning_type": "non_persistent",
                                  "timing": {"start": "2026-11-02T10:00:00Z", "end": None, "charging": 0, "error": 0,
                                             "pause": 0}, "runs": []})
        elif ability == "scheduling.show":
            self.reply(msg, 200, self.schedule)
        elif ability == "scheduling.update":
            ev = body.get("event", {})
            self.schedule["events"] = [e for e in self.schedule["events"] if e.get("id") != ev.get("id")] + [ev]
            self.reply(msg, 200, self.schedule)
        elif ability == "scheduling.delete":
            self.schedule["events"] = [e for e in self.schedule["events"] if e.get("id") != body.get("id")]
            self.reply(msg, 200, self.schedule)
        elif ability in ("settings.robot_language", "settings.set_robot_language"):
            if ability.startswith("settings.set_") and body.get("language"):
                self.language = body["language"]
            self.reply(msg, 200, {"language": getattr(self, "language", "en"),
                                  "available_languages": ["en", "en-gb", "de", "es", "fr-fr", "it", "nl", "sv"]})
        elif ability in ("settings.cleaning_options", "settings.set_cleaning_options"):
            if "force_floorplan" in body:
                self.force_floorplan = bool(body["force_floorplan"])
            self.reply(msg, 200, {"force_floorplan": getattr(self, "force_floorplan", False)})
        elif ability and ability.startswith("settings."):
            self.reply(msg, 200, {})
        elif ability == "utilities.find_me":
            self.reply(msg, 200, {})
        elif ability == "debug.sleep":  # tests only: answer after a delay
            time.sleep(float(body.get("seconds", 1)))
            self.reply(msg, 200, {"slept": body.get("seconds", 1)})
        elif ability == "debug.ignore":  # tests only: never answer
            pass
        elif ability == "maps.promote_floorplan":
            self.stats["promotes"] += 1
            if self.a.save_promote:
                os.makedirs(self.a.save_promote, exist_ok=True)
                with open(os.path.join(self.a.save_promote, "promote_%d.json" % self.stats["promotes"]), "w") as f:
                    json.dump(body, f)
            self.reply(msg, self.a.promote_code, {})
        elif ability == "maps.demote_floorplan":
            self.stats["demotes"] += 1
            self.reply(msg, 200, {})
        elif ability == "slow.never":
            pass  # never answer, to test the 504 path
        else:
            self.reply(msg, 404, {"error": "unknown ability %s" % ability})

    def reader(self):
        while not self.stop.is_set():
            try:
                pkt = self.recv_packet()
            except (OSError, ssl.SSLError) as e:
                log(self.a.serial, "read error: %s" % e)
                break
            if pkt is None:
                log(self.a.serial, "server closed the connection")
                break
            if pkt == b"\x06":
                self.stats["server_heartbeats"] += 1
                continue
            msg = json.loads(pkt)
            if msg.get("type") == "request":
                threading.Thread(target=self.handle_request, args=(msg,), daemon=True).start()
            elif msg.get("type") == "response":
                slot = self.pending.pop(msg.get("id"), None)
                if slot:
                    slot["msg"] = msg
                    slot["event"].set()
            else:
                log(self.a.serial, "unexpected: %s" % pkt[:120])
        self.stop.set()

    def request(self, service, body, timeout=60, escape_slashes=False):
        rid = str(uuid.uuid4())
        slot = {"event": threading.Event(), "msg": None}
        self.pending[rid] = slot
        text = json.dumps({"type": "request", "id": rid, "to": {"service": service}, "body": body})
        if escape_slashes:
            text = text.replace("/", "\\/")
        self.send_raw(text.encode())
        slot["event"].wait(timeout)
        return slot["msg"]

    def upload_maps(self, settings=None):
        self.uploads += 1
        floor, path = apartment_maps(seed=hash(self.a.serial) % 1000 + self.uploads)
        if self.a.noise_kb:
            floor += os.urandom(self.a.noise_kb * 1024)  # incompressible padding: bigger packets
        run_id = str(uuid.uuid4())
        settings = settings or {"mode": "auto", "navigation_mode": "normal"}
        body = {
            "rank_uuid": run_id,
            "started_by": "app",
            "battery_consumed": 14,
            "cleaning_complete": True,
            "timing": {"start": "2026-11-02T10:00:00Z", "end": "2026-11-02T10:42:%02dZ" % self.uploads,
                       "charging": 0, "error": 0, "pause": 0},
            "runs": [{"timing": {"start": "2026-11-02T10:00:00Z", "end": "2026-11-02T10:42:00Z", "charging": 0,
                                 "error": 0, "pause": 0},
                      "track_uuid": None, "state": "done", "stats": {"area": 31.5, "pickup_count": 0},
                      "settings": settings}],
            "robot": {"base": {"x": 1.25, "y": -0.5, "dir": 90}},
            "map": {"origin": {"x": -40000, "y": -40000},
                    "rank_binary": base64.b64encode(floor).decode(),
                    "real_binary": base64.b64encode(path).decode()},
        }
        log(self.a.serial, "uploading run %s: floor %d B, path %d B compressed" % (run_id, len(floor), len(path)))
        print("RESULT sha floor=%s path=%s run=%s" % (hashlib.sha256(floor).hexdigest(),
                                                       hashlib.sha256(path).hexdigest(), run_id), flush=True)
        t = time.time()
        resp = self.request("maps.create", body, escape_slashes=self.a.escape_slashes)
        log(self.a.serial, "maps.create answered in %.2fs: %s" % (time.time() - t, resp))
        print("RESULT maps.create code=%s run=%s" % (resp and resp.get("code"), run_id), flush=True)
        return run_id, resp

    def run(self):
        self.connect()
        self.send_json({"signature": "fake-signature", "serial": self.a.serial, "nonce": "123"})
        login = json.loads(self.recv_packet())
        log(self.a.serial, "login response: %s" % login)
        assert login["code"] == 200 and login["body"]["robot_id"] == self.a.serial
        threading.Thread(target=self.reader, daemon=True).start()

        def heartbeats():
            while not self.stop.wait(self.a.hb):
                try:
                    self.send_raw(b"\x06")
                except OSError:
                    return
        threading.Thread(target=heartbeats, daemon=True).start()

        time.sleep(1)
        self.event_state()
        for _ in range(self.a.uploads if self.a.maps else 0):
            self.upload_maps()
        if self.a.oversize:
            log(self.a.serial, "sending an oversize header (%d bytes)" % self.a.oversize)
            with self.lock:
                self.sock.sendall(struct.pack(">I", self.a.oversize))
        end = time.time() + self.a.duration
        while time.time() < end and not self.stop.is_set():
            time.sleep(0.2)
        if self.a.close_packet:
            self.send_raw(b"\x00")
        log(self.a.serial, "done, stats %s, link %s" % (self.stats, "dropped" if self.stop.is_set() else "up"))
        print("RESULT stats %s" % json.dumps(self.stats), flush=True)
        self.stop.set()
        try:
            self.sock.close()
        except OSError:
            pass


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    p = argparse.ArgumentParser()
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=3443)
    p.add_argument("--serial", default="TESTD9SERIAL")
    p.add_argument("--label", default="OPS12345-D9")
    p.add_argument("--cafile", default=os.path.join(here, "..", "certs", "cert.pem"))
    p.add_argument("--tls12", action="store_true")
    p.add_argument("--maps", action="store_true", help="upload run(s) right after login")
    p.add_argument("--uploads", type=int, default=1)
    p.add_argument("--noise-kb", type=int, default=0)
    p.add_argument("--escape-slashes", action="store_true", help='send "/" as "\\/" like some JSON encoders')
    p.add_argument("--oversize", type=int, default=0, help="send a packet header this large")
    p.add_argument("--hb", type=float, default=20.0, help="heartbeat interval")
    p.add_argument("--duration", type=float, default=10.0)
    p.add_argument("--clean-seconds", type=float, default=4.0)
    p.add_argument("--close-packet", action="store_true")
    p.add_argument("--save-promote", default="", help="directory to save promote payloads in")
    p.add_argument("--promote-code", type=int, default=200)
    a = p.parse_args()
    Robot(a).run()


if __name__ == "__main__":
    main()
