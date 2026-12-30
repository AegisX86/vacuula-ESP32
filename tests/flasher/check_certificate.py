#!/usr/bin/env python3
"""
Checks a certificate the web flasher made, for tests/flasher/certificate.test.mjs.

  python3 check_certificate.py <cert.pem> <key.pem> [<host-build-dir> <workdir>]

1. With Python's cryptography: the certificate has the same subject,
   names and extensions as one from scripts/certificate.py, is signed by
   its own key, and the key is unencrypted PKCS#8.
2. With a host build: the server (mbedTLS, as on the board) loads it from
   a settings image, and a pretend robot that trusts only this
   certificate logs in.

Prints "ok" or "FAIL" per check; exits 1 if any failed.
"""
import datetime
import os
import signal
import subprocess
import sys
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "scripts"))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import certificate  # noqa: E402
from make_settings import build_image  # noqa: E402

from cryptography import x509  # noqa: E402
from cryptography.hazmat.primitives import serialization  # noqa: E402
from cryptography.hazmat.primitives.asymmetric import rsa  # noqa: E402

FAILS = []
HTTP_PORT, GEN4_PORT = 18095, 13455


def check(condition, what):
    print(("ok   " if condition else "FAIL ") + what, flush=True)
    if not condition:
        FAILS.append(what)


def extensions(cert):
    """{oid: (critical, value)} with values that compare equal when they mean the same."""
    return {extension.oid.dotted_string: (extension.critical, extension.value) for extension in cert.extensions}


def check_like_python(cert_pem, key_pem):
    ours = x509.load_pem_x509_certificate(cert_pem)
    reference_pem, _ = certificate.make_certificate("vacuula-esp")
    reference = x509.load_pem_x509_certificate(reference_pem)

    check(ours.subject == reference.subject, "subject is %s" % ours.subject.rfc4514_string())
    check(ours.issuer == ours.subject, "issuer is the subject (self-signed)")
    ours_extensions, reference_extensions = extensions(ours), extensions(reference)
    check(set(ours_extensions) == set(reference_extensions), "same extensions as scripts/certificate.py")
    for oid, (critical, value) in reference_extensions.items():
        if oid in ("2.5.29.14", "2.5.29.35"):  # key identifiers differ by key; checked below
            continue
        check(ours_extensions.get(oid) == (critical, value), "extension %s matches (%s)" % (oid, type(value).__name__))

    public_key = ours.public_key()
    ski = ours.extensions.get_extension_for_class(x509.SubjectKeyIdentifier).value
    check(ski == x509.SubjectKeyIdentifier.from_public_key(public_key), "subject key identifier is the key's")
    aki = ours.extensions.get_extension_for_class(x509.AuthorityKeyIdentifier).value
    check(aki.key_identifier == ski.digest, "authority key identifier is its own")
    check(isinstance(public_key, rsa.RSAPublicKey) and public_key.key_size == 2048
          and public_key.public_numbers().e == 65537, "RSA 2048, exponent 65537")
    try:
        ours.verify_directly_issued_by(ours)
        signed = True
    except Exception:  # noqa: BLE001
        signed = False
    check(signed, "signature verifies with its own key")

    now = datetime.datetime.now(datetime.timezone.utc)
    start, end = ours.not_valid_before_utc, ours.not_valid_after_utc
    check(datetime.timedelta(hours=23) < now - start < datetime.timedelta(hours=25), "valid from a day ago")
    check(abs((end - now) - datetime.timedelta(days=3650)) < datetime.timedelta(hours=1), "valid for 3650 days")

    check(key_pem.startswith(b"-----BEGIN PRIVATE KEY-----"), "key is unencrypted PKCS#8")
    key = serialization.load_pem_private_key(key_pem, password=None)
    check(key.public_key().public_numbers() == public_key.public_numbers(), "key belongs to the certificate")
    check(certificate.describe(cert_pem).startswith("SHA256 "), "make_settings.py --show can describe it")


def check_with_mbedtls(cert_path, cert_pem, key_pem, build, work):
    os.makedirs(work, exist_ok=True)
    image_path = os.path.join(work, "flasher-cert.bin")
    with open(image_path, "wb") as image:
        image.write(build_image({"hostname": "vacuula-esp", "tls_certificate": cert_pem.decode(),
                                 "tls_private_key": key_pem.decode()}))
    environment = dict(os.environ, VACUULA_DATA=os.path.join(work, "flasher-cert-data"), HTTP_PORT=str(HTTP_PORT),
                       GEN4_PORT=str(GEN4_PORT), VACUULA_CERT_DIR="none", VACUULA_SETTINGS=image_path)
    log_path = os.path.join(work, "flasher-cert.log")
    server = subprocess.Popen([os.path.join(build, "vacuula_host")], cwd=ROOT, env=environment,
                              stdout=open(log_path, "w"), stderr=subprocess.STDOUT)
    try:
        for _ in range(50):
            try:
                urllib.request.urlopen("http://127.0.0.1:%d/api/server" % HTTP_PORT, timeout=2)
                break
            except OSError:
                time.sleep(0.1)
        served = urllib.request.urlopen("http://127.0.0.1:%d/api/cert" % HTTP_PORT, timeout=5).read()
        check(served == cert_pem, "the server (mbedTLS) uses it from a settings image")
        robot = subprocess.run([sys.executable, os.path.join(ROOT, "host", "fake_robot.py"), "--port", str(GEN4_PORT),
                                "--serial", "FLASHERCERT1", "--cafile", cert_path, "--duration", "1"],
                               cwd=ROOT, capture_output=True, text=True, timeout=30)
        check("login response" in robot.stdout + robot.stderr, "a robot trusting only this certificate logs in")
    finally:
        server.send_signal(signal.SIGTERM)
        try:
            server.wait(3)
        except subprocess.TimeoutExpired:
            server.kill()


def main():
    cert_path, key_path = sys.argv[1:3]
    with open(cert_path, "rb") as cert_file, open(key_path, "rb") as key_file:
        cert_pem, key_pem = cert_file.read(), key_file.read()
    check_like_python(cert_pem, key_pem)
    if len(sys.argv) >= 5:
        check_with_mbedtls(cert_path, cert_pem, key_pem, sys.argv[3], sys.argv[4])
    sys.exit(1 if FAILS else 0)


if __name__ == "__main__":
    main()
