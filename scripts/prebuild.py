"""
Vacuula ESP32, PlatformIO pre-build step

Author: Aigis (P.R_Aigis), 2026

Runs before every PlatformIO build; also runnable on its own with
`python scripts/prebuild.py`.

1. Makes sure include/secrets.h exists (copies the example and stops the
   build the first time so you can fill it in).
2. Makes sure certs/cert.pem + certs/privkey.pem exist. If neither is there a
   self-signed certificate equivalent to upstream's ssl/vacuula.cnf is
   generated. To reuse an existing Vacuula server's certificate (so robots
   already set up for it keep working), copy its data/ssl/cert.pem and
   data/ssl/privkey.pem into certs/ before building.
3. Writes src/generated/cert_data.h, web_page.h (the /esp status page) and
   webapp_assets.h (the upstream web app from webapp/, gzipped) so they are
   compiled into the firmware.
4. For the OTA env, passes OTA_PASSWORD / VACUULA_HOSTNAME from secrets.h to
   espota, and stops if there is no password (the firmware only enables OTA
   with one).

Release envs (custom_release = yes) skip 1, 2 and 4: they build the
firmware other people flash with the web flasher, which must not contain
the builder's Wi-Fi details or key. Their settings come from the settings
partition (src/core/settings.h).

Nothing generated here may be committed: certs/ holds the TLS private key,
and src/generated/ contains a copy of it.
"""

import gzip
import io
import os
import re
import shutil
import sys

try:
    Import("env")  # type: ignore  # noqa: F821  (provided by PlatformIO/SCons)
    IN_PIO = True
except NameError:
    env = None
    IN_PIO = False

if IN_PIO:
    PROJECT_DIR = env.subst("$PROJECT_DIR")  # type: ignore
else:
    PROJECT_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

INCLUDE = os.path.join(PROJECT_DIR, "include")
sys.path.insert(0, os.path.join(PROJECT_DIR, "scripts"))
import certificate  # noqa: E402  (scripts/certificate.py, shared with tools/make_settings.py)
CERTS = os.path.join(PROJECT_DIR, "certs")
GENERATED = os.path.join(PROJECT_DIR, "src", "generated")
CERT = os.path.join(CERTS, "cert.pem")
KEY = os.path.join(CERTS, "privkey.pem")
RAW_DELIM = "VACUULA_RAW"


def log(message):
    print("[vacuula] " + message)


def fail(message):
    """Print a boxed error and stop the build."""
    print("\n" + "=" * 72 + "\n[vacuula] " + message + "\n" + "=" * 72 + "\n")
    if IN_PIO:
        env.Exit(1)  # type: ignore
    sys.exit(1)


def option(name, default):
    """A custom_* option from platformio.ini, or the default outside PlatformIO."""
    if IN_PIO:
        try:
            return env.GetProjectOption(name, default)  # type: ignore
        except Exception:
            return default
    return default


def read_defines(path):
    """The string #defines of a header ({"WIFI_SSID": "..."}); commented-out ones are skipped."""
    defines = {}
    if not os.path.exists(path):
        return defines
    with open(path, encoding="utf-8") as header:
        for line in header:
            match = re.match(r'\s*#define\s+(\w+)\s+"([^"]*)"', line)
            if match:
                defines[match.group(1)] = match.group(2)
    return defines


# --------------------------------------------------------------------------
# 1. secrets.h
# --------------------------------------------------------------------------
def check_secrets():
    secrets = os.path.join(INCLUDE, "secrets.h")
    example = os.path.join(INCLUDE, "secrets.example.h")
    if not os.path.exists(secrets):
        shutil.copyfile(example, secrets)
        fail("Created include/secrets.h from the example.\n"
             "Fill in your Wi-Fi details and timezone, then build again.")
    defines = read_defines(secrets)
    if defines.get("WIFI_SSID", "your-ssid") == "your-ssid":
        log("WARNING: include/secrets.h still has the example Wi-Fi SSID")
    return defines


# --------------------------------------------------------------------------
# 2. certificate
# --------------------------------------------------------------------------
def generate_cert(hostname):
    def install_in_platformio_python():
        env.Execute('"$PYTHONEXE" -m pip install --quiet cryptography')  # type: ignore
    certificate.ensure_cryptography(install_in_platformio_python if IN_PIO else None)
    bits = int(option("custom_cert_rsa_bits", "2048"))
    days = int(option("custom_cert_days", "3650"))
    log("generating a %d-bit RSA certificate valid for %d days in certs/" % (bits, days))
    cert_pem, key_pem = certificate.make_certificate(hostname, bits, days)
    os.makedirs(CERTS, exist_ok=True)
    # The key file is readable by the owner only
    key_descriptor = os.open(KEY, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(key_descriptor, "wb") as key_file:
        key_file.write(key_pem)
    with open(CERT, "wb") as cert_file:
        cert_file.write(cert_pem)


def describe_cert():
    """Log the fingerprint, expiry and names of certs/cert.pem."""
    with open(CERT, "rb") as cert_file:
        log("certificate " + certificate.describe(cert_file.read()))


def check_cert(hostname):
    have_cert, have_key = os.path.exists(CERT), os.path.exists(KEY)
    if have_cert != have_key:
        fail("certs/ has only one of cert.pem / privkey.pem. Add the other one, or delete both to generate a new pair.")
    if not have_cert:
        generate_cert(hostname)
    else:
        log("using existing certs/cert.pem + certs/privkey.pem")
    with open(CERT, encoding="utf-8") as cert_file:
        cert = cert_file.read()
    with open(KEY, encoding="utf-8") as key_file:
        key = key_file.read()
    if "BEGIN CERTIFICATE" not in cert:
        fail("certs/cert.pem is not a PEM certificate")
    if "PRIVATE KEY" not in key:
        fail("certs/privkey.pem is not a PEM private key")
    if "ENCRYPTED" in key:
        fail("certs/privkey.pem is password protected; the ESP32 needs an unencrypted key")
    describe_cert()
    return cert, key


# --------------------------------------------------------------------------
# 3. generated headers
# --------------------------------------------------------------------------
def write_if_changed(path, text):
    """Leave unchanged files alone so PlatformIO doesn't rebuild everything."""
    if os.path.exists(path):
        with open(path, encoding="utf-8") as existing:
            if existing.read() == text:
                return
    with open(path, "w", encoding="utf-8", newline="\n") as output:
        output.write(text)
    log("wrote " + os.path.relpath(path, PROJECT_DIR))


def raw_literal(name, text):
    """A C++ raw string constant holding `text`."""
    if (")" + RAW_DELIM) in text:
        fail("content of %s collides with the raw string delimiter" % name)
    return 'static const char %s[] = R"%s(%s)%s";\n' % (name, RAW_DELIM, text, RAW_DELIM)


def generate_headers(cert, key):
    os.makedirs(GENERATED, exist_ok=True)
    banner = "// GENERATED by scripts/prebuild.py - do not edit, do not commit.\n#pragma once\n"
    write_if_changed(os.path.join(GENERATED, "cert_data.h"),
                     banner + raw_literal("VACUULA_CERT_PEM", cert) + raw_literal("VACUULA_KEY_PEM", key))
    with open(os.path.join(PROJECT_DIR, "web", "index.html"), encoding="utf-8") as page_file:
        page = page_file.read()
    write_if_changed(os.path.join(GENERATED, "web_page.h"), banner + raw_literal("VACUULA_WEB_PAGE", page))


# Content types as upstream's server (Python mimetypes) sends them
MIME = {
    ".html": "text/html", ".js": "text/javascript", ".mjs": "text/javascript", ".css": "text/css",
    ".svg": "image/svg+xml", ".png": "image/png", ".jpg": "image/jpeg", ".jpeg": "image/jpeg",
    ".gif": "image/gif", ".ico": "image/vnd.microsoft.icon", ".webp": "image/webp", ".json": "application/json",
    ".webmanifest": "application/manifest+json", ".txt": "text/plain", ".woff": "font/woff", ".woff2": "font/woff2",
    ".ttf": "font/ttf", ".map": "application/json", ".wasm": "application/wasm",
}


def fix_manifest_paths(raw):
    """Point an old web app manifest at / instead of /web.

    Upstream 1.1.0's manifests use start_url, scope and icon paths under /web,
    but its server (and this one) answers /web/... with a redirect to /. An
    app installed to the home screen would then start outside its own scope
    and the manifest icons would come back as index.html. Upstream 1.1.1
    switched to relative paths, which work as they are, so a manifest
    without any /web path is passed through unchanged."""
    import json
    manifest = json.loads(raw.decode("utf-8"))

    def strip_web(path):
        if path == "/web":
            return "/"
        return path[len("/web"):] if path.startswith("/web/") else path

    paths = [manifest.get(key) for key in ("id", "start_url", "scope")]
    paths += [icon.get("src") for icon in manifest.get("icons", [])]
    if not any(isinstance(path, str) and strip_web(path) != path for path in paths):
        return raw

    for key in ("id", "start_url", "scope"):
        if isinstance(manifest.get(key), str):
            manifest[key] = strip_web(manifest[key])
    for icon in manifest.get("icons", []):
        if isinstance(icon.get("src"), str):
            icon["src"] = strip_web(icon["src"])
    return (json.dumps(manifest, indent=2) + "\n").encode("utf-8")


def add_port_credit(raw):
    """Add this port's credit under the server version on the app's settings page.

    The upstream app is embedded as built, so the line is added by a small
    script in index.html instead of a change to the app's source. It looks
    for the "Vacuula 1.1.1" version text the settings page shows and puts
    the credit (and the repository link, once PORT_URL is set) on the line
    under it. If a future app version words that differently, the script
    finds nothing and changes nothing. Text and link come from
    include/config.h."""
    import json
    defines = read_defines(os.path.join(INCLUDE, "config.h"))
    credit = defines.get("PORT_CREDIT", "")
    url = defines.get("PORT_URL", "")
    if not credit:
        return raw
    if url and not re.match(r"https://[^\s\"'<>]+$", url):
        fail("PORT_URL in include/config.h must be an https:// address")

    def js_string(text):
        # JSON is valid JavaScript; "</" is escaped so it can't close the tag
        return json.dumps(text).replace("</", "<\\/")

    script = """<script>
/* Added by Vacuula ESP32 (scripts/prebuild.py): a credit line under the
   server version on the settings page. Not part of the upstream app. */
(function () {
  var CREDIT = %s, LINK = %s, scheduled = false;
  function addCredit() {
    scheduled = false;
    document.querySelectorAll("span").forEach(function (version) {
      if (version.dataset.espPort || !/^Vacuula \\d+\\.\\d+\\.\\d+/.test(version.textContent)) return;
      version.dataset.espPort = "1";
      var line = document.createElement("span");
      line.textContent = CREDIT;
      if (LINK) {
        var link = document.createElement("a");
        link.href = LINK;
        link.target = "_blank";
        link.rel = "noopener";
        link.style.color = "inherit";
        link.textContent = "docs and updates";
        line.appendChild(document.createTextNode(" \\u00b7 "));
        line.appendChild(link);
      }
      version.after(document.createElement("br"), line);
    });
  }
  /* The app renders pages as you navigate, so watch for the version text */
  new MutationObserver(function () {
    if (!scheduled) { scheduled = true; requestAnimationFrame(addCredit); }
  }).observe(document.documentElement, { childList: true, subtree: true });
})();
</script>
""" % (js_string(credit), js_string(url))
    html = raw.decode("utf-8")
    if "</body>" not in html:
        log("WARNING: index.html has no </body>, credit line not added")
        return raw
    return html.replace("</body>", script + "</body>", 1).encode("utf-8")


def generate_webapp_header():
    """Gzip every file of webapp/ into a C array with a lookup table."""
    source_dir = os.path.join(PROJECT_DIR, "webapp")
    output_path = os.path.join(GENERATED, "webapp_assets.h")
    files = []
    if os.path.isdir(source_dir):
        for root, _, names in os.walk(source_dir):
            for name in sorted(names):
                full_path = os.path.join(root, name)
                url_path = "/" + os.path.relpath(full_path, source_dir).replace(os.sep, "/")
                if url_path in ("/VERSION", "/README.md"):
                    continue
                if not re.fullmatch(r"[A-Za-z0-9._/-]+", url_path):
                    fail("webapp/ file name can't be served safely: %r" % url_path)
                files.append((url_path, full_path))
    files.sort()
    if not any(url_path == "/index.html" for url_path, _ in files):
        log("WARNING: webapp/index.html missing, the upstream web UI will not be served")
    version = ""
    version_file = os.path.join(source_dir, "VERSION")
    if os.path.exists(version_file):
        with open(version_file, encoding="utf-8") as version_input:
            version = re.sub(r"[^A-Za-z0-9._+-]", "", version_input.read().strip())

    lines = ["// GENERATED by scripts/prebuild.py from webapp/ - do not edit, do not commit.", "#pragma once",
             "#include <cstddef>", "#include <cstdint>", '#include "../core/webapp.h"', ""]
    table = []
    total_raw = total_gz = 0
    for index, (url_path, full_path) in enumerate(files):
        with open(full_path, "rb") as asset:
            raw = asset.read()
        if url_path.endswith(".webmanifest"):
            raw = fix_manifest_paths(raw)
        if url_path == "/index.html":
            raw = add_port_credit(raw)
        buffer = io.BytesIO()
        # mtime=0 keeps the output identical between builds
        with gzip.GzipFile(fileobj=buffer, mode="wb", compresslevel=9, mtime=0) as compressor:
            compressor.write(raw)
        gz = buffer.getvalue()
        total_raw += len(raw)
        total_gz += len(gz)
        mime = MIME.get(os.path.splitext(url_path)[1].lower(), "application/octet-stream")
        hex_bytes = ",".join("0x%02x" % byte for byte in gz)
        body = "\n".join(hex_bytes[start:start + 120] for start in range(0, len(hex_bytes), 120))
        lines.append("static const uint8_t kWebAsset%d[] = {\n%s};" % (index, body))
        table.append('    {"%s", "%s", kWebAsset%d, %d, %d},' % (url_path, mime, index, len(gz), len(raw)))
    if not table:
        table.append("    {nullptr, nullptr, nullptr, 0, 0},")
    lines.append("static const WebAsset kWebAssets[] = {\n%s\n};" % "\n".join(table))
    lines.append("static const size_t kWebAssetCount = %d;" % len(files))
    lines.append('static const char kWebAppVersion[] = "%s";' % version)
    write_if_changed(output_path, "\n".join(lines) + "\n")
    log("web app %s: %d files, %.0f KB -> %.0f KB gzipped" % (version or "(no VERSION)", len(files),
                                                              total_raw / 1024, total_gz / 1024))


# --------------------------------------------------------------------------
# 4. OTA upload settings
# --------------------------------------------------------------------------
def configure_ota(defines):
    """Point espota at the board and give it the OTA password."""
    if not IN_PIO or env.subst("$UPLOAD_PROTOCOL") != "espota":  # type: ignore
        return
    host = defines.get("VACUULA_HOSTNAME")
    if host:
        env.Replace(UPLOAD_PORT=host + ".local")  # type: ignore
    password = defines.get("OTA_PASSWORD")
    if not password:
        fail("Over-the-air upload needs OTA_PASSWORD in include/secrets.h.\n"
             "Set it, flash once over USB, then OTA uploads work.")
    env.Append(UPLOADERFLAGS=["--auth=" + password])  # type: ignore


def is_release_build():
    return option("custom_release", "no").strip().lower() in ("yes", "true", "1")


def main():
    if is_release_build():
        # The firmware for other people: none of the builder's own settings
        # or key may end up in it. include/config.h leaves secrets.h out
        # when VACUULA_RELEASE_BUILD is defined; the certificate is left
        # out here. Settings come from the settings partition instead.
        log("release build: nothing from include/secrets.h or certs/ goes into this firmware")
        env.Append(CPPDEFINES=[("VACUULA_RELEASE_BUILD", 1)])  # type: ignore
        generate_headers("", "")
        generate_webapp_header()
        return
    defines = check_secrets() if IN_PIO else read_defines(os.path.join(INCLUDE, "secrets.h"))
    hostname = defines.get("VACUULA_HOSTNAME", "vacuula-esp")
    cert, key = check_cert(hostname)
    generate_headers(cert, key)
    generate_webapp_header()
    configure_ota(defines)


main()
