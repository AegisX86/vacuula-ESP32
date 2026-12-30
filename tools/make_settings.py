#!/usr/bin/env python3
"""
Vacuula ESP32, settings partition writer

Author: Aigis (P.R_Aigis), 2026

Builds the image the firmware reads from its "settings" partition: Wi-Fi
details, names, timezone, OTA password and the TLS certificate the robots
see. The web flasher writes the same format from the browser; this is the
reference version, and the way to test a release build without it.

  # your current setup, from include/secrets.h and certs/
  python3 tools/make_settings.py --from-secrets include/secrets.h --certs certs -o settings.bin

  # from scratch, with a new certificate (robots then need setting up again)
  python3 tools/make_settings.py --ssid "My Wi-Fi" --password "..." \\
      --timezone America/Los_Angeles --timezone-posix "PST8PDT,M3.2.0,M11.1.0" --new-cert -o settings.bin

  # look inside an image (passwords and the key are not shown)
  python3 tools/make_settings.py --show settings.bin

Then flash it (16 MB boards; 0x500000 on 8 MB boards):
  python3 -m esptool --chip esp32s3 --port <PORT> write_flash 0x600000 settings.bin

The file holds your Wi-Fi password and the TLS private key, so it is
written readable by you only. Don't share it.

Format: see src/core/settings.h.
"""
import argparse
import json
import os
import re
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "scripts"))

MAGIC = b"VSET"
FORMAT_VERSION = 1
HEADER = struct.Struct("<4sBBHII")  # magic, version, flags, reserved, payload length, CRC-32
PARTITION_BYTES = 64 * 1024
OFFSETS = {"16MB": 0x600000, "8MB": 0x500000}

# The keys the firmware knows (src/core/settings.cpp, field_for)
KEYS = ["wifi_ssid", "wifi_password", "hostname", "static_ip", "gateway", "subnet", "dns", "extra_hosts",
        "timezone", "timezone_posix", "ota_password", "tls_certificate", "tls_private_key"]
SECRET_KEYS = {"wifi_password", "ota_password", "tls_private_key"}


def build_image(settings):
    """The partition image for a {key: string} dict."""
    unknown = set(settings) - set(KEYS)
    if unknown:
        raise ValueError("unknown settings: " + ", ".join(sorted(unknown)))
    payload = json.dumps(settings, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    if HEADER.size + len(payload) > PARTITION_BYTES:
        raise ValueError("settings are too large for the partition")
    return HEADER.pack(MAGIC, FORMAT_VERSION, 0, 0, len(payload), zlib.crc32(payload) & 0xFFFFFFFF) + payload


def read_image(image):
    """The {key: string} dict in an image, or raise ValueError saying why not."""
    if len(image) < HEADER.size:
        raise ValueError("too short")
    magic, version, flags, reserved, length, crc = HEADER.unpack_from(image)
    if magic != MAGIC:
        raise ValueError("blank" if image[:HEADER.size] == b"\xff" * HEADER.size else "not a settings image")
    if version != FORMAT_VERSION or flags or reserved:
        raise ValueError("format %d, flags %d: not something this tool reads" % (version, flags))
    payload = image[HEADER.size:HEADER.size + length]
    if len(payload) != length or zlib.crc32(payload) & 0xFFFFFFFF != crc:
        raise ValueError("damaged (length or checksum)")
    return json.loads(payload.decode("utf-8"))


def defines_from_header(path):
    """String and number-list #defines from secrets.h; commented-out ones are skipped."""
    found = {}
    with open(path, encoding="utf-8") as header:
        for line in header:
            match = re.match(r'\s*#define\s+(\w+)\s+"((?:[^"\\]|\\.)*)"', line)
            if match:
                found[match.group(1)] = bytes(match.group(2), "utf-8").decode("unicode_escape").encode(
                    "latin-1").decode("utf-8")
                continue
            match = re.match(r"\s*#define\s+(\w+)\s+(\d+\s*,\s*\d+\s*,\s*\d+\s*,\s*\d+)\s*$", line)
            if match:
                found[match.group(1)] = ".".join(part.strip() for part in match.group(2).split(","))
    return found


def settings_from_secrets(path):
    defines = defines_from_header(path)
    mapping = {"WIFI_SSID": "wifi_ssid", "WIFI_PASSWORD": "wifi_password", "VACUULA_HOSTNAME": "hostname",
               "STATIC_IP": "static_ip", "STATIC_GATEWAY": "gateway", "STATIC_SUBNET": "subnet", "STATIC_DNS": "dns",
               "VACUULA_EXTRA_HOSTS": "extra_hosts", "VACUULA_TZ_IANA": "timezone",
               "VACUULA_TZ_POSIX": "timezone_posix", "OTA_PASSWORD": "ota_password"}
    return {key: defines[name] for name, key in mapping.items() if name in defines}


def write_private(path, data):
    descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(descriptor, "wb") as output:
        output.write(data)


def show(path):
    with open(path, "rb") as image_file:
        image = image_file.read()
    try:
        settings = read_image(image)
    except ValueError as error:
        print("%s: %s" % (path, error))
        return 1
    print("%s: format %d, %d bytes of settings" % (path, FORMAT_VERSION, HEADER.unpack_from(image)[4]))
    for key in KEYS:
        if key not in settings:
            continue
        value = settings[key]
        if key in SECRET_KEYS:
            value = "(set, %d characters)" % len(value) if value else "(empty)"
        elif key == "tls_certificate":
            import certificate
            value = certificate.describe(value.encode())
        print("  %-16s %s" % (key, value))
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--from-secrets", metavar="SECRETS_H", help="start from the values in include/secrets.h")
    parser.add_argument("--ssid")
    parser.add_argument("--password", help="Wi-Fi password")
    parser.add_argument("--hostname")
    parser.add_argument("--static-ip")
    parser.add_argument("--gateway")
    parser.add_argument("--subnet")
    parser.add_argument("--dns")
    parser.add_argument("--extra-hosts")
    parser.add_argument("--timezone", help="IANA name, e.g. America/Los_Angeles")
    parser.add_argument("--timezone-posix", help="POSIX rule, e.g. PST8PDT,M3.2.0,M11.1.0")
    parser.add_argument("--ota-password")
    certificate_source = parser.add_mutually_exclusive_group()
    certificate_source.add_argument("--certs", metavar="DIR", help="use DIR/cert.pem and DIR/privkey.pem")
    certificate_source.add_argument("--new-cert", action="store_true", help="make a new certificate")
    parser.add_argument("-o", "--output", default="settings.bin")
    parser.add_argument("--flash-size", choices=sorted(OFFSETS), default="16MB")
    parser.add_argument("--show", metavar="IMAGE", help="describe an existing image and exit")
    arguments = parser.parse_args()

    if arguments.show:
        return show(arguments.show)

    settings = settings_from_secrets(arguments.from_secrets) if arguments.from_secrets else {}
    for option, key in (("ssid", "wifi_ssid"), ("password", "wifi_password"), ("hostname", "hostname"),
                        ("static_ip", "static_ip"), ("gateway", "gateway"), ("subnet", "subnet"), ("dns", "dns"),
                        ("extra_hosts", "extra_hosts"), ("timezone", "timezone"),
                        ("timezone_posix", "timezone_posix"), ("ota_password", "ota_password")):
        value = getattr(arguments, option)
        if value is not None:
            settings[key] = value

    if arguments.certs:
        with open(os.path.join(arguments.certs, "cert.pem"), encoding="ascii") as cert_file:
            settings["tls_certificate"] = cert_file.read()
        with open(os.path.join(arguments.certs, "privkey.pem"), encoding="ascii") as key_file:
            settings["tls_private_key"] = key_file.read()
    elif arguments.new_cert:
        import certificate
        certificate.ensure_cryptography()
        cert_pem, key_pem = certificate.make_certificate(settings.get("hostname", "vacuula-esp"))
        settings["tls_certificate"], settings["tls_private_key"] = cert_pem.decode(), key_pem.decode()
        print("new certificate:", certificate.describe(cert_pem))
        print("robots set up for another certificate must be set up again for this one")

    if "wifi_ssid" not in settings:
        print("note: no Wi-Fi network given; a release build will wait for one")
    if "tls_certificate" not in settings:
        print("note: no certificate given; a release build can't accept robots without one")

    image = build_image(settings)
    write_private(arguments.output, image)
    print("wrote %s (%d bytes, %d settings)" % (arguments.output, len(image), len(settings)))
    print("flash it with:\n  python3 -m esptool --chip esp32s3 --port <PORT> write_flash 0x%X %s" % (
        OFFSETS[arguments.flash_size], arguments.output))
    return 0


if __name__ == "__main__":
    sys.exit(main())
