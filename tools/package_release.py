#!/usr/bin/env python3
"""
Vacuula ESP32, firmware package for the web flasher

Author: Aigis (P.R_Aigis), 2026

Copies a release build into flasher/firmware/ with the manifest the
flasher reads (see flasher/js/firmware.js). Build first, then package:

  pio run -e esp32s3_n16r8_release
  python3 tools/package_release.py                 # that env
  python3 tools/package_release.py ENV [ENV ...]   # others

Every offset comes from the build's own partition table, so nothing here
needs changing when the layout does. Each file is listed with its size
and SHA-256, and the flasher refuses a file that doesn't match.

The package ends up on a web page, so this refuses a build that has
secrets compiled in: a private key, or the Wi-Fi or OTA password from
include/secrets.h. Only release builds (custom_release = yes) are meant
to be packaged.
"""
import glob
import hashlib
import json
import os
import re
import shutil
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, ".."))
OUTPUT = os.path.join(ROOT, "flasher", "firmware")
sys.path.insert(0, HERE)
from make_settings import defines_from_header  # noqa: E402

DEFAULT_ENVS = ["esp32s3_n16r8_release"]

# What the page says about each board; the key is the env without "_release"
BOARDS = {
    "esp32s3_n16r8": "ESP32-S3 DevKitC N16R8 (16 MB flash, 8 MB PSRAM)",
    "xiao_esp32s3": "Seeed XIAO ESP32-S3 (8 MB flash)",
    "xiao_esp32s3_plus": "Seeed XIAO ESP32-S3 Plus (16 MB flash)",
}
CHIP = "ESP32-S3"  # every board above
PSRAM_MB = 8       # and every one needs this much; the flasher warns about boards with less
BOOTLOADER_OFFSET = 0x0  # where the ESP32-S3's ROM looks for it


# ---------------------------------------------------------------------------
#   Reading the build
# ---------------------------------------------------------------------------

def firmware_version():
    with open(os.path.join(ROOT, "include", "config.h"), encoding="utf-8") as config:
        match = re.search(r'#define\s+FIRMWARE_VERSION\s+"([^"]+)"', config.read())
    if not match:
        sys.exit("FIRMWARE_VERSION not found in include/config.h")
    return match.group(1)


def partitions_in(table):
    """[(type, subtype, offset, size)] from a binary partition table (see flasher/js/partitions.js)."""
    found = []
    for start in range(0, len(table) - 31, 32):
        magic, kind, subtype, offset, size = struct.unpack_from("<HBBII", table, start)
        if magic != 0x50AA:
            break
        found.append((kind, subtype, offset, size))
    return found


def layout(table):
    """The offsets the flasher needs, and the flash size the table is for."""
    partitions = partitions_in(table)
    apps = sorted(offset for kind, _, offset, _ in partitions if kind == 0)
    otadata = [offset for kind, subtype, offset, _ in partitions if kind == 1 and subtype == 0]
    if not apps or not otadata:
        sys.exit("the partition table has no app or otadata partition")
    end = max(offset + size for _, _, offset, size in partitions)
    flash_bytes = 1 << (end - 1).bit_length()  # the table fills the chip, rounded up
    return {"app": apps[0], "boot_app0": otadata[0], "flash_size": "%dMB" % (flash_bytes >> 20)}


def find_boot_app0():
    """boot_app0.bin, which marks the first app slot as the one to start. It ships with the Arduino core."""
    home = os.environ.get("PLATFORMIO_CORE_DIR", os.path.join(os.path.expanduser("~"), ".platformio"))
    pattern = os.path.join(home, "packages", "framework-arduinoespressif32*", "tools", "partitions", "boot_app0.bin")
    matches = sorted(glob.glob(pattern))
    if not matches:
        sys.exit("boot_app0.bin not found under %s; build once with PlatformIO first" % home)
    return matches[0]


# ---------------------------------------------------------------------------
#   The secrets check
# ---------------------------------------------------------------------------

# A PEM private key: its header line, then a line of base64. The header on
# its own is in every build, because mbedTLS has it as text to recognise
# keys by (followed there by a zero byte, not key data).
PEM_KEY = re.compile(rb"-----BEGIN (?:RSA |EC )?PRIVATE KEY-----\r?\n[A-Za-z0-9+/=]{40}")


def secrets_in(firmware):
    """What private the firmware contains, as a list of descriptions (empty is good)."""
    found = ["a PEM private key"] if PEM_KEY.search(firmware) else []
    # Your own key, if this folder has one: any of its base64 lines would give it away
    key_path = os.path.join(ROOT, "certs", "privkey.pem")
    if os.path.exists(key_path):
        with open(key_path, "rb") as key_file:
            lines = [line.strip() for line in key_file if len(line.strip()) >= 40 and not line.startswith(b"-----")]
        if any(line in firmware for line in lines):
            found.append("the key from certs/privkey.pem")
    secrets_path = os.path.join(ROOT, "include", "secrets.h")
    if os.path.exists(secrets_path):
        defines = defines_from_header(secrets_path)
        for name in ("WIFI_PASSWORD", "OTA_PASSWORD"):
            value = defines.get(name, "")
            if len(value) >= 8 and value.encode("utf-8") in firmware:
                found.append("%s from include/secrets.h" % name)
    return found


# ---------------------------------------------------------------------------
#   Packaging
# ---------------------------------------------------------------------------

def file_entry(role, source, target_dir, board, offset):
    with open(source, "rb") as input_file:
        data = input_file.read()
    name = os.path.basename(source)
    with open(os.path.join(target_dir, name), "wb") as output_file:
        output_file.write(data)
    return {
        "role": role,
        "path": "%s/%s" % (board, name),
        "offset": offset,
        "size": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
    }


def check_build(env):
    """What packaging an env needs, after checking it is built and safe to publish. Exits saying why not."""
    build_dir = os.path.join(ROOT, ".pio", "build", env)
    sources = {name: os.path.join(build_dir, name + ".bin") for name in ("bootloader", "partitions", "firmware")}
    missing = [path for path in sources.values() if not os.path.exists(path)]
    if missing:
        sys.exit("%s is not built (missing %s). Run: pio run -e %s" % (env, ", ".join(missing), env))

    board = env[: -len("_release")] if env.endswith("_release") else env
    if board not in BOARDS:
        sys.exit("no description for board %s; add it to BOARDS in this script" % board)

    with open(sources["firmware"], "rb") as firmware_file:
        leaked = secrets_in(firmware_file.read())
    if leaked:
        sys.exit("%s has secrets compiled in (%s). Package a release build: pio run -e esp32s3_n16r8_release"
                 % (env, ", ".join(leaked)))

    with open(sources["partitions"], "rb") as table_file:
        offsets = layout(table_file.read())
    return {"board": board, "sources": sources, "offsets": offsets}


def package(checked, boot_app0):
    board, sources, offsets = checked["board"], checked["sources"], checked["offsets"]
    target_dir = os.path.join(OUTPUT, board)
    os.makedirs(target_dir, exist_ok=True)
    files = [
        file_entry("bootloader", sources["bootloader"], target_dir, board, BOOTLOADER_OFFSET),
        file_entry("partitions", sources["partitions"], target_dir, board, 0x8000),
        file_entry("boot_app0", boot_app0, target_dir, board, offsets["boot_app0"]),
        file_entry("app", sources["firmware"], target_dir, board, offsets["app"]),
    ]
    return {
        "board": board,
        "description": BOARDS[board],
        "chip": CHIP,
        "flash_size": offsets["flash_size"],
        "psram_mb": PSRAM_MB,
        "files": files,
    }


def main():
    envs = sys.argv[1:] or DEFAULT_ENVS
    if any(env.startswith("-") for env in envs):
        print(__doc__)
        return
    # Everything is checked before anything is written, so a refused build
    # leaves the previous package as it was
    checked = [check_build(env) for env in envs]
    boot_app0 = find_boot_app0()

    # Start clean, so a file from an older package can't linger next to the new one
    if os.path.isdir(OUTPUT):
        shutil.rmtree(OUTPUT)
    os.makedirs(OUTPUT)
    manifest = {"name": "Vacuula ESP32", "version": firmware_version(),
                "builds": [package(build, boot_app0) for build in checked]}
    with open(os.path.join(OUTPUT, "manifest.json"), "w", encoding="utf-8", newline="\n") as output:
        json.dump(manifest, output, indent=2)
        output.write("\n")
    for build in manifest["builds"]:
        size = sum(entry["size"] for entry in build["files"])
        print("packaged %s %s for %s (%s, %d KB)" % (manifest["name"], manifest["version"], build["board"],
                                                     build["flash_size"], size // 1024))
    print("in %s" % os.path.relpath(OUTPUT))


if __name__ == "__main__":
    main()
