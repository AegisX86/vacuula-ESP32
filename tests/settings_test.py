#!/usr/bin/env python3
"""
Settings partition test against the host build.

Starts host/main_host.cpp with different settings images (VACUULA_SETTINGS)
and checks that the server uses what the image says: Wi-Fi-independent
parts only, since a PC has no Wi-Fi to join. A release build is simulated
with VACUULA_CERT_DIR=none (nothing compiled in).

  python3 tests/settings_test.py <build-dir> <workdir>

Images are made with tools/make_settings.py, the reference writer.
"""
import importlib.util
import json
import os
import shutil
import signal
import subprocess
import sys
import time
import urllib.error
import urllib.request

BUILD, WORK = sys.argv[1:3]
HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
HTTP_PORT, GEN4_PORT = 18090, 13453
BASE = "http://127.0.0.1:%d" % HTTP_PORT
FAILS = []

spec = importlib.util.spec_from_file_location("make_settings", os.path.join(ROOT, "tools", "make_settings.py"))
make_settings = importlib.util.module_from_spec(spec)
spec.loader.exec_module(make_settings)
sys.path.insert(0, os.path.join(ROOT, "scripts"))
import certificate  # noqa: E402


def check(condition, what):
    print(("  ok   " if condition else "  FAIL ") + what, flush=True)
    if not condition:
        FAILS.append(what)


def http(path, host=None):
    request = urllib.request.Request(BASE + path, headers={"Host": host} if host else {})
    try:
        with urllib.request.urlopen(request, timeout=10) as response:
            return response.status, response.read()
    except urllib.error.HTTPError as error:
        return error.code, error.read()


def status():
    return json.loads(http("/api/debug/status")[1])


class Server:
    def __init__(self, name, settings_path, cert_dir):
        os.makedirs(WORK, exist_ok=True)
        data = os.path.join(WORK, name + "-data")
        shutil.rmtree(data, ignore_errors=True)
        environment = dict(os.environ, VACUULA_DATA=data, HTTP_PORT=str(HTTP_PORT), GEN4_PORT=str(GEN4_PORT),
                           VACUULA_CERT_DIR=cert_dir, VACUULA_SETTINGS=settings_path or "")
        self.log_path = os.path.join(WORK, name + ".log")
        self.process = subprocess.Popen([os.path.join(BUILD, "vacuula_host")], cwd=ROOT, env=environment,
                                        stdout=open(self.log_path, "w"), stderr=subprocess.STDOUT)
        for _ in range(50):
            try:
                http("/api/server")
                return
            except OSError:
                time.sleep(0.1)

    def log(self):
        with open(self.log_path) as log_file:
            return log_file.read()

    def stop(self):
        self.process.send_signal(signal.SIGTERM)
        try:
            self.process.wait(3)
        except subprocess.TimeoutExpired:
            self.process.kill()


def robot_logs_in(cafile):
    """A fake robot that checks the server's certificate against cafile."""
    result = subprocess.run([sys.executable, os.path.join(ROOT, "host", "fake_robot.py"), "--port", str(GEN4_PORT),
                             "--serial", "SETTINGSTEST1", "--cafile", cafile, "--duration", "1"],
                            cwd=ROOT, capture_output=True, text=True, timeout=30)
    return "login response" in result.stdout + result.stderr


def write(path, data):
    with open(path, "wb") as output:
        output.write(data)


def main():
    os.makedirs(WORK, exist_ok=True)
    certificate.ensure_cryptography()
    cert_pem, key_pem = certificate.make_certificate("kitchen-vac")
    new_cafile = os.path.join(WORK, "settings-cert.pem")
    write(new_cafile, cert_pem)
    compiled_cafile = os.path.join(ROOT, "certs", "cert.pem")

    good = {"wifi_ssid": "∅ SPACE", "wifi_password": "correct horse battery", "hostname": "kitchen-vac",
            "timezone": "Europe/Berlin", "timezone_posix": "CET-1CEST,M3.5.0,M10.5.0/3",
            "extra_hosts": "vacuum.example.com", "ota_password": "", "tls_certificate": cert_pem.decode(),
            "tls_private_key": key_pem.decode()}
    good_path = os.path.join(WORK, "good.bin")
    write(good_path, make_settings.build_image(good))

    print("release build with written settings")
    server = Server("release-good", good_path, "none")
    try:
        current = status()
        check(current["settings_source"] == "partition" and current["settings_problem"] == "",
              "settings partition in use, no problem reported")
        check(current["timezone"] == "Europe/Berlin", "timezone from the settings")
        check(json.loads(http("/api/server")[1])["timezone"] == "Europe/Berlin", "/api/server reports it too")
        check(http("/api/cert")[1] == cert_pem, "/api/cert serves the certificate from the settings")
        check(http("/api/robots", host="vacuum.example.com")[0] == 200, "extra host from the settings is accepted")
        check(http("/api/robots", host="evil.example.com")[0] == 403, "other host names are still refused")
        check(robot_logs_in(new_cafile), "a robot trusting the settings certificate logs in")
        check(not robot_logs_in(compiled_cafile), "a robot trusting the compiled certificate does not")
        log = server.log()
        check("correct horse" not in log and "PRIVATE KEY" not in log, "no password or key in the log")
        check("correct horse" not in http("/api/debug/status")[1].decode(), "no password in the status")
    finally:
        server.stop()

    print("damaged settings fall back to the compiled ones")
    damaged = bytearray(make_settings.build_image(good))
    damaged[-5] ^= 0x01
    damaged_path = os.path.join(WORK, "damaged.bin")
    write(damaged_path, bytes(damaged))
    server = Server("damaged", damaged_path, os.path.join(ROOT, "certs"))
    try:
        current = status()
        check(current["settings_source"] == "compiled" and "checksum" in current["settings_problem"],
              "damaged image rejected, reason shown: %r" % current["settings_problem"])
        check(http("/api/cert")[1] == open(compiled_cafile, "rb").read(), "compiled certificate in use")
        check(robot_logs_in(compiled_cafile), "robots trusting the compiled certificate still log in")
    finally:
        server.stop()

    print("one bad value rejects the whole image")
    for key, value, expected in (("hostname", "Kitchen_Vac", "hostname"), ("static_ip", "192.168.1.300", "static_ip"),
                                 ("wifi_password", "short", "wifi_password"), ("timezone", "Europe/Berlin; rm", "timezone")):
        bad = dict(good, **{key: value})
        bad_path = os.path.join(WORK, "bad.bin")
        write(bad_path, make_settings.build_image(bad))
        server = Server("bad", bad_path, os.path.join(ROOT, "certs"))
        try:
            current = status()
            check(current["settings_source"] == "compiled" and current["settings_problem"].startswith(expected),
                  "%s=%r refused: %r" % (key, value, current["settings_problem"]))
        finally:
            server.stop()

    print("blank partition")
    blank_path = os.path.join(WORK, "blank.bin")
    write(blank_path, b"\xff" * 65536)
    server = Server("blank-personal", blank_path, os.path.join(ROOT, "certs"))
    try:
        current = status()
        check(current["settings_source"] == "compiled" and current["settings_problem"] == "",
              "personal build: compiled settings, nothing reported")
    finally:
        server.stop()
    server = Server("blank-release", blank_path, "none")
    try:
        check(http("/api/cert")[0] == 404, "release build without settings: no certificate to download")
        check(not robot_logs_in(compiled_cafile), "...and no robot can connect")
        check("no TLS certificate" in server.log(), "...which the log explains")
    finally:
        server.stop()

    print("tools/make_settings.py")
    secrets_path = os.path.join(WORK, "secrets.h")
    with open(secrets_path, "w", encoding="utf-8") as secrets:
        secrets.write('#define WIFI_SSID     "∅ SPACE"\n#define WIFI_PASSWORD "pass\\"word123"\n'
                      '#define STATIC_IP      192, 168, 1, 50\n#define STATIC_GATEWAY 192, 168, 1, 1\n'
                      '#define STATIC_SUBNET  255, 255, 255, 0\n// #define OTA_PASSWORD "not-this-one"\n'
                      '#define VACUULA_TZ_IANA  "America/Los_Angeles"\n')
    converted = make_settings.settings_from_secrets(secrets_path)
    check(converted == {"wifi_ssid": "∅ SPACE", "wifi_password": 'pass"word123', "static_ip": "192.168.1.50",
                        "gateway": "192.168.1.1", "subnet": "255.255.255.0", "timezone": "America/Los_Angeles"},
          "reads secrets.h, UTF-8 SSID, escapes and static IP included, skips commented lines")
    check(make_settings.read_image(make_settings.build_image(converted)) == converted, "image round trip")
    output = os.path.join(WORK, "cli.bin")
    subprocess.run([sys.executable, os.path.join(ROOT, "tools", "make_settings.py"), "--from-secrets", secrets_path,
                    "--certs", os.path.join(ROOT, "certs"), "-o", output], check=True, capture_output=True)
    check(oct(os.stat(output).st_mode & 0o777) == "0o600", "the image file is readable by its owner only")
    shown = subprocess.run([sys.executable, os.path.join(ROOT, "tools", "make_settings.py"), "--show", output],
                           capture_output=True, text=True).stdout
    check('word123' not in shown and "PRIVATE" not in shown and "wifi_ssid" in shown, "--show hides the secrets")

    print("\n%d failure(s)" % len(FAILS))
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
