#!/usr/bin/env python3
"""
Vacuula ESP32, hostile network tests

Author: Aigis (P.R_Aigis), 2026

Starts the host build of the server and attacks it the way something on
the same network could: broken TLS, silent and slow clients, devices that
pretend to be robots, oversized and malformed packets, path traversal,
DNS rebinding, cross-site requests, huge uploads. After every attack the
server must still be up and answering, and nothing may land outside its
data directory.

Run it against the sanitizer build to catch memory errors as well:

  python3 tests/hostile.py <build-asan>/vacuula_host <workdir>

Takes about a minute and a half; several checks wait out the server's
own timeouts (TLS handshake 20 s, login 30 s).
"""
import json
import os
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
import uuid
import zlib

SERVER, WORK = sys.argv[1], sys.argv[2]
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HTTP_PORT, GEN4_PORT = 18180, 18443
BASE = "http://127.0.0.1:%d" % HTTP_PORT
FAILS = []


def check(condition, what):
    print(("  ok   " if condition else "  FAIL ") + what, flush=True)
    if not condition:
        FAILS.append(what)


# ---- HTTP -------------------------------------------------------------------------

def http(method, path, body=None, headers=None, timeout=15):
    request = urllib.request.Request(BASE + path, data=body, method=method, headers=headers or {})
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            return response.status, response.read()
    except urllib.error.HTTPError as error:
        return error.code, error.read()


def raw_http(data, read=True, timeout=15):
    """Send raw bytes to the HTTP port and return whatever comes back."""
    sock = socket.create_connection(("127.0.0.1", HTTP_PORT), timeout=timeout)
    chunks = []
    try:
        try:
            sock.sendall(data)
        except (BrokenPipeError, ConnectionResetError):
            pass  # the server may hang up before we finish sending; read what it said
        if not read:
            return sock
        while True:
            try:
                chunk = sock.recv(65536)
            except (socket.timeout, ConnectionResetError):
                break
            if not chunk:
                break
            chunks.append(chunk)
        return b"".join(chunks)
    finally:
        if read:
            sock.close()


def server_alive():
    try:
        status, _ = http("GET", "/api/server", timeout=10)
        return status == 200
    except Exception:
        return False


# ---- Robot link --------------------------------------------------------------------

def tls_connect():
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    raw = socket.create_connection(("127.0.0.1", GEN4_PORT), timeout=40)
    return context.wrap_socket(raw)


def send_packet(sock, body):
    sock.sendall(struct.pack(">I", len(body)) + body)


def recv_packet(sock):
    header = b""
    while len(header) < 4:
        chunk = sock.recv(4 - len(header))
        if not chunk:
            return None
        header += chunk
    (length,) = struct.unpack(">I", header)
    body = b""
    while len(body) < length:
        chunk = sock.recv(length - len(body))
        if not chunk:
            return None
        body += chunk
    return body


def closed_by_server(sock, timeout=40):
    """True if the server closes the connection within `timeout`."""
    sock.settimeout(timeout)
    try:
        while True:
            data = sock.recv(4096)
            if not data:
                return True
    except (ConnectionResetError, ssl.SSLError, BrokenPipeError):
        return True
    except socket.timeout:
        return False


def login(serial):
    """Log in as a robot and answer info.robot. Returns the socket."""
    sock = tls_connect()
    send_packet(sock, json.dumps({"signature": "x", "serial": serial}).encode())
    response = json.loads(recv_packet(sock))
    assert response["code"] == 200, response
    info = json.loads(recv_packet(sock))
    send_packet(sock, json.dumps({"type": "response", "id": info["id"], "code": 200,
                                  "body": {"serial_number": "LABEL-" + serial}}).encode())
    return sock


def wait_for_response(sock, request_id, timeout=20):
    sock.settimeout(timeout)
    while True:
        packet = recv_packet(sock)
        if packet is None:
            return None
        if packet in (b"\x06", b"\x00"):
            continue
        message = json.loads(packet)
        if message.get("id") == request_id:
            return message


def pgm(width, height, maxval=255, pixels=None, extra=b""):
    if pixels is None:
        pixels = bytes(width * height * (1 if maxval < 256 else 2))
    return zlib.compress(b"P5\n# Neato metadata: origin_x=-40000 origin_y=-40000 resolution=40 alignment=0.008727\n"
                         + b"%d %d\n%d\n" % (width, height, maxval) + pixels + extra, 9)


def maps_create(sock, rank_uuid, floor, path):
    import base64
    request_id = str(uuid.uuid4())
    send_packet(sock, json.dumps({
        "type": "request", "id": request_id, "to": {"service": "maps.create"},
        "body": {"rank_uuid": rank_uuid, "rank_binary": base64.b64encode(floor).decode(),
                 "real_binary": base64.b64encode(path).decode(), "robot": {"base": {"x": 1, "y": 2, "dir": 0}},
                 "map": {"origin": {"x": -40000, "y": -40000}}, "timing": {"end": "2026-11-12T10:00:00Z"},
                 "runs": [], "started_by": "app", "battery_consumed": 3, "cleaning_complete": True}}).encode())
    return wait_for_response(sock, request_id)


# ---- The tests ---------------------------------------------------------------------

def test_tls_garbage():
    print("robot link: broken clients")
    sock = socket.create_connection(("127.0.0.1", GEN4_PORT), timeout=10)
    sock.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n" + os.urandom(2000))
    check(closed_by_server(sock, 10), "plain text on the TLS port is dropped")
    sock.close()
    check(server_alive(), "server still up after TLS garbage")


def test_silent_clients():
    # Fill every robot slot with connections that never finish the handshake
    idle = [socket.create_connection(("127.0.0.1", GEN4_PORT), timeout=60) for _ in range(3)]
    for _ in range(50):  # until the server has accepted all three
        status, body = http("GET", "/api/debug/status")
        if status == 200 and json.loads(body)["robot_sessions"] == 3:
            break
        time.sleep(0.1)
    extra = socket.create_connection(("127.0.0.1", GEN4_PORT), timeout=5)
    check(closed_by_server(extra, 5), "a fourth connection is refused while slots are full")
    started = time.time()
    dropped = all(closed_by_server(sock, 30) for sock in idle)
    check(dropped and time.time() - started < 30, "silent connections are dropped by the handshake timeout")
    for sock in idle:
        sock.close()
    time.sleep(0.5)
    robot = login("SLOTTEST")
    check(robot is not None, "a real robot can connect once the squatters are gone")
    robot.close()


def test_prelogin_limits():
    print("robot link: before login")
    sock = tls_connect()
    sock.sendall(struct.pack(">I", 1024 * 1024))  # announce 1 MB before logging in
    check(closed_by_server(sock, 10), "a 1 MB packet before login is refused")
    sock.close()

    sock = tls_connect()
    send_packet(sock, json.dumps({"type": "event", "body": {}}).encode())
    check(closed_by_server(sock, 10), "a first message that isn't a login is refused")
    sock.close()

    for bad_serial in ["../../etc", "a/b", "x" * 200, "", "serial with spaces", "nul\u0000byte"]:
        sock = tls_connect()
        send_packet(sock, json.dumps({"signature": "x", "serial": bad_serial}).encode())
        check(closed_by_server(sock, 10), "login with serial %r is refused" % bad_serial[:20])
        sock.close()
    check(not os.path.exists(os.path.join(WORK, "etc")), "no directory created outside the data dir")

    sock = tls_connect()
    send_packet(sock, b'{"signature": "x", "serial": "JUNK1"} trailing junk')
    check(closed_by_server(sock, 10), "a login with trailing junk is refused")
    sock.close()

    sock = tls_connect()  # TLS up, then nothing: the login deadline must apply
    started = time.time()
    check(closed_by_server(sock, 40) and time.time() - started > 20, "a connection that never logs in is dropped")
    sock.close()


def test_logged_in_robot():
    print("robot link: a logged-in robot misbehaving")
    robot = login("HOSTILE1")
    time.sleep(0.3)

    # Traversal in the run id
    reply = maps_create(robot, "../../../escape", pgm(4, 4), pgm(4, 4))
    check(reply is not None and reply["code"] == 500, "maps.create with a traversal id is refused")
    check(not any(os.path.exists(os.path.join(WORK, name)) for name in ("escape.f", "escape.p")),
          "nothing written outside the store")

    # Absurd map sizes
    reply = maps_create(robot, str(uuid.uuid4()), zlib.compress(b"P5\n100000 100000\n255\n" + bytes(64)), pgm(4, 4))
    check(reply is not None and reply["code"] == 500, "a 100000 x 100000 map is refused")

    # A valid map with a decompression bomb after the pixels
    bomb_id = str(uuid.uuid4())
    bomb = pgm(2000, 2000, extra=bytes(200 * 1024 * 1024))
    reply = maps_create(robot, bomb_id, pgm(2000, 2000), bomb)
    check(reply is not None and reply["code"] == 201, "a map with a trailing zip bomb is stored")
    started = time.time()
    status, body = http("GET", "/api/robot/HOSTILE1/run/%s" % bomb_id, timeout=60)
    check(status == 200 and time.time() - started < 20, "converting it stops after the last row (%.1f s)"
          % (time.time() - started))

    # Events: a frame with line breaks must reach the web app as one line,
    # one with trailing junk not at all
    stream = raw_http(b"GET /api/robot/HOSTILE1/connect HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", read=False)
    stream.settimeout(5)
    time.sleep(0.5)
    send_packet(robot, b'{\n"type":\n"event",\n\n"to": {"service": "peer.state"},\n\n"body": {"x": "data: injected"}}')
    send_packet(robot, b'{"type": "event", "body": {"junk": 1}} {"more": 2}')
    time.sleep(1)
    received = b""
    try:
        while True:
            chunk = stream.recv(65536)
            if not chunk:
                break
            received += chunk
    except socket.timeout:
        pass
    stream.close()
    text = received.decode("utf-8", "replace")
    data_lines = [line for line in text.split("\n") if line.startswith("data: ")]
    check(len(data_lines) == 1 and '"x": "data: injected"' in data_lines[0], "event with line breaks arrives as one line")
    check('"junk"' not in text, "event with trailing junk is not forwarded")

    # A response to nobody, and garbage
    send_packet(robot, json.dumps({"type": "response", "id": "nobody", "code": 200, "body": {}}).encode())
    send_packet(robot, os.urandom(500))
    send_packet(robot, b"[" * 5000)
    time.sleep(0.5)
    check(server_alive(), "server still up after junk from a logged-in robot")

    # Oversize packet after login is refused too, without allocating it
    robot.sendall(struct.pack(">I", 0xFFFFFFF0))
    check(closed_by_server(robot, 10), "a 4 GB packet header closes the link")
    robot.close()
    check(server_alive(), "server still up after the 4 GB header")


def test_large_maps():
    print("robot link: large but legitimate maps")
    robot = login("BIGHOME1")
    time.sleep(0.3)
    # Each map travels as one base64 string. ArduinoJson's default limit is
    # 65535 characters per string, which made 0.3.5 and earlier drop any
    # upload whose floor map was over ~48 KB compressed, unless the whole
    # packet was over 256 KB (those take a path that skips the map strings).
    for floor_kb in (60, 120, 180):
        side = int((floor_kb * 1024) ** 0.5)
        floor = pgm(side, side, pixels=os.urandom(side * side))  # random pixels barely compress
        run_id = str(uuid.uuid4())
        try:
            reply = maps_create(robot, run_id, floor, pgm(side, side))
        except socket.timeout:
            reply = None  # 0.3.5 never answered these
        check(reply is not None and reply["code"] == 201,
              "a %d KB floor map (%d KB packet) is stored" % (len(floor) // 1024, len(floor) * 4 // 3 // 1024))
        status, body = http("GET", "/api/robot/BIGHOME1/maps/%s" % run_id, timeout=60)
        check(status == 200 and json.loads(body).get("width") == side, "...and opens in the app")
    robot.close()


def test_command_injection():
    print("web API: requests that could reach the robot")
    robot = login("HOSTILE2")
    time.sleep(0.3)
    status, _ = http("POST", "/api/robot/HOSTILE2/command",
                     b'{"ability": "state.show"}, "to": {"service": "evil"}', {"Content-Type": "application/json"})
    check(status == 400, "command body with extra JSON after it -> 400")
    status, _ = http("POST", "/api/robot/HOSTILE2/command", b"{'ability': 'state.show'}")
    check(status == 400, "single-quoted JSON -> 400")
    robot.close()


def test_http_attacks():
    print("web API: hostile browsers and clients")
    status, _ = http("GET", "/api/robots", headers={"Host": "attacker.example.com"})
    check(status == 403, "DNS rebinding (foreign Host) -> 403")
    status, _ = http("GET", "/api/robots", headers={"Host": "vacuula-esp.local"})
    check(status == 200, "local name in Host -> 200")
    status, _ = http("POST", "/api/robot/HOSTILE1", b'{"name": "pwned"}',
                     {"Origin": "http://attacker.example.com", "Content-Type": "application/json"})
    check(status == 403, "cross-site POST (CSRF) -> 403")
    status, _ = http("POST", "/api/robot/HOSTILE1", b'{"name": "pwned"}', {"Sec-Fetch-Site": "cross-site"})
    check(status == 403, "POST marked cross-site -> 403")
    status, _ = http("POST", "/api/robot/HOSTILE1", b'{"name": "Renamed"}', {"Origin": BASE})
    check(status == 200, "same-origin POST -> 200")
    status, _ = http("POST", "/api/robot/HOSTILE1", json.dumps({"name": "x" * 1000}).encode())
    check(status == 400, "a 1000 character name -> 400")
    _, headers_reply = http("GET", "/api/robots")
    reply = raw_http(b"OPTIONS /api/robots HTTP/1.1\r\nHost: 127.0.0.1\r\nOrigin: http://evil.example\r\n\r\n")
    check(b"Access-Control-Allow-Origin" not in reply, "no CORS headers for other sites")

    for path in ["/../../../../etc/passwd", "/%2e%2e/%2e%2e/etc/passwd", "/api/debug/mapfile/..%2f..%2f/x/floor",
                 "/api/robot/..%2F..%2F/maps/x", "/assets/../../certs/privkey.pem", "/%00"]:
        status, body = http("GET", path)
        check(b"PRIVATE KEY" not in body and b"root:" not in body, "traversal %s leaks nothing" % path)

    reply = raw_http(b"POST /api/robot/X HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 99999999999\r\n\r\n")
    check(reply.startswith(b"HTTP/1.1 413"), "a 100 GB Content-Length is refused up front")
    reply = raw_http(b"POST /api/robot/X HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: -5\r\n\r\n")
    check(reply.startswith(b"HTTP/1.1 413") or reply.startswith(b"HTTP/1.1 400"), "a negative Content-Length is refused")
    reply = raw_http(b"GET / HTTP/1.1\r\n" + b"X-Long: " + b"a" * 100000 + b"\r\n\r\n")
    check(reply.startswith(b"HTTP/1.1 431") or reply == b"", "100 KB of headers is refused")

    # Boundaries for a floor plan that doesn't exist, and too many shapes
    shape = {"id": "b", "name": "n", "color": "#fff", "type": "polygon", "vertices": [[0, 0], [1, 0], [0, 1]],
             "enabled": True, "function": "nogo"}
    status, _ = http("POST", "/api/robot/HOSTILE1/maps/does-not-exist/boundaries", json.dumps([shape]).encode())
    check(status == 404, "boundaries for an unknown floor plan -> 404")
    status, _ = http("POST", "/api/robot/HOSTILE1/maps/x/boundaries", json.dumps([shape] * 100).encode())
    check(status == 400, "100 boundaries (limit 64) -> 400")
    status, _ = http("POST", "/api/robot/HOSTILE1/maps/x/boundaries", json.dumps([shape] * 1000).encode())
    check(status == 413, "a 150 KB boundary list -> 413")
    bad = dict(shape, vertices=[[1e308, "x"]])
    status, _ = http("POST", "/api/robot/HOSTILE1/maps/x/boundaries", json.dumps([bad]).encode())
    check(status == 400, "boundary with non-numeric corners -> 400")

    # Event stream limit: a new stream closes the oldest one
    streams = []
    for _ in range(4):
        streams.append(raw_http(b"GET /api/events HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", read=False))
        time.sleep(0.2)
    newest = raw_http(b"GET /api/events HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n", read=False, timeout=5)
    newest.settimeout(5)
    check(newest.recv(64).startswith(b"HTTP/1.1 200"), "a fifth event stream is accepted")
    check(closed_by_server(streams[0], 5), "and the oldest stream is closed to make room")
    for stream in streams + [newest]:
        stream.close()
    # Closed tabs are noticed within about a second, not at the next keepalive
    time.sleep(2)
    status, body = http("GET", "/api/debug/status")
    check(status == 200 and json.loads(body)["event_streams"] == 0, "closed streams are cleaned up promptly")

    # Slowloris: headers that never finish
    slow = raw_http(b"GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n", read=False, timeout=30)
    slow.settimeout(30)
    started = time.time()
    try:
        closed = slow.recv(10) == b""
    except (ConnectionResetError, socket.timeout):
        closed = True
    check(closed and time.time() - started < 25, "a client that never finishes its headers is dropped")
    slow.close()
    check(server_alive(), "server still up after the HTTP attacks")


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    data = os.path.join(WORK, "data")
    os.makedirs(data)
    environment = dict(os.environ, HTTP_PORT=str(HTTP_PORT), GEN4_PORT=str(GEN4_PORT), VACUULA_DATA=data,
                       VACUULA_CERT_DIR=os.path.join(ROOT, "certs"), VACUULA_WEB=os.path.join(ROOT, "web/index.html"),
                       ASAN_OPTIONS="detect_leaks=0:abort_on_error=1", UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1")
    log = open(os.path.join(WORK, "server.log"), "w")
    server = subprocess.Popen([SERVER], cwd=ROOT, env=environment, stdout=log, stderr=subprocess.STDOUT)
    try:
        for _ in range(50):
            if server_alive():
                break
            time.sleep(0.2)
        test_tls_garbage()
        test_prelogin_limits()
        test_silent_clients()
        test_logged_in_robot()
        test_large_maps()
        test_command_injection()
        test_http_attacks()
        check(server.poll() is None, "server process never died")
    finally:
        server.terminate()
        server.wait(10)
        log.close()
    with open(os.path.join(WORK, "server.log"), errors="replace") as file:
        server_log = file.read()
    check("ERROR: AddressSanitizer" not in server_log and "runtime error" not in server_log,
          "no sanitizer reports in the server log")
    print("\n%d failure(s)" % len(FAILS))
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
