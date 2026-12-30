# Web flasher

Puts the Vacuula ESP32 firmware and its settings on a board from Chrome or Edge, over Web Serial. Nothing to
install for the person using it. The page is plain HTML, CSS and JavaScript modules; the only build step is for
the two libraries in `vendor/`.

## Running it on your own computer

From the repository folder:

```
pio run -e esp32s3_n16r8_release          # 1. the release firmware
python3 tools/package_release.py          # 2. into flasher/firmware/, with its manifest
cd flasher && npm install && npm run vendor  # 3. esptool-js and x509 into flasher/vendor/
cd ..
python3 -m http.server 8000 --bind 127.0.0.1 --directory flasher
```

Then open <http://localhost:8000> in Chrome or Edge. Web Serial only works on `https://` pages and on
`localhost`, which is why it is served rather than opened as a file. Steps 1 to 3 are only needed again when the
firmware or a library version changes.

The first `npm install` writes `package-lock.json`, which pins every package to an exact version; keep it in the
repository. From then on, `npm ci` installs exactly what it lists.

`package_release.py` refuses a build that has a private key or your Wi-Fi or OTA password compiled in, since the
package is meant to be published. Release builds have none.

## What each choice writes

| Choice              | Writes                                                                              | Keeps                         |
| ------------------- | ----------------------------------------------------------------------------------- | ----------------------------- |
| Install             | erases the chip, then bootloader, partition table, app slot selector, app, settings | nothing                       |
| Update the firmware | bootloader, partition table, app slot selector, app (and settings, if it has none)  | settings, robots, maps, runs  |
| Change the settings | the settings partition                                                              | firmware, robots, maps, runs  |
| Erase the settings  | the settings partition, as erased flash                                             | firmware, robots, maps, runs  |
| Erase everything    | erases the chip                                                                     | nothing                       |

An update is only offered when the board's storage partition (robots, maps, runs) and settings partition are in
the same place in the new firmware's partition table; otherwise it would lose them, and the page says so. A board
from before 0.4.0 has no settings partition: the update makes one, and asks for the settings, because the release
firmware has none compiled in. Its certificate was compiled in from `certs/`, so "Use my own files" with
`certs/cert.pem` and `certs/privkey.pem` keeps robots that were set up with it working.

Firmware is offered by chip and flash size. The page also reads how much PSRAM the chip reports, and when that is
less than the build needs (`psram_mb` in the manifest) it says so and asks for a confirmation before writing. It
doesn't block the board, in case the report is wrong.

After writing, the page restarts the board and shows its log until it reports its address.

## Privacy

The page loads nothing from other sites (its content security policy holds it to that), stores nothing, and sends
nothing anywhere. The Wi-Fi password and the certificate's private key go from the form to the board. The
certificate is made with the browser's WebCrypto. The backup file, if you save one, holds the private key, so keep
it somewhere private.

## Files

| File                 | What                                                                              |
| -------------------- | --------------------------------------------------------------------------------- |
| `index.html`         | the page: five steps, connect to done                                             |
| `style.css`          | how it looks                                                                      |
| `js/main.js`         | the steps and the form                                                            |
| `js/board.js`        | the board, over esptool-js: connect, read, write, restart, boot log               |
| `js/settings.js`     | the settings image, with the firmware's own checks (mirrors `src/core/settings.cpp`) |
| `js/partitions.js`   | partition tables, and whether an update can keep what is on the board             |
| `js/firmware.js`     | the firmware package and its checksums                                            |
| `js/certificate.js`  | making, reading and backing up the TLS certificate                                |
| `js/timezones.js`    | IANA name to POSIX rule; made by `tools/make_timezones.py`                        |
| `vendor/`            | esptool-js and @peculiar/x509, made by `build-vendor.mjs`; see its README         |
| `firmware/`          | the firmware package, made by `tools/package_release.py`                          |

`tests/flasher/` has the tests: the settings image against `tools/make_settings.py` and the firmware's own parser,
certificates against Python's `cryptography` and the board's mbedTLS, and the page's flows against a pretend board.
