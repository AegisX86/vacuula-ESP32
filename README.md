# Vacuula ESP32

A port of [Vacuula](https://github.com/vacuula/vacuula) to the ESP32-S3. Vacuula is a local replacement for Neato's cloud for Neato robot vacuums; this runs its Gen4 side (D8, D9, D10) on a board that costs a few dollars instead of a Raspberry Pi or a Docker host. Upstream's web app is served unchanged, so the interface is the one you already know.

Version 0.4.1, matching Vacuula 1.1.1.

Once the board is flashed and a robot is pointed at it:

- `http://vacuula-esp.local/` is the upstream Vacuula web app (port 80).
- `http://vacuula-esp.local/esp` is a page I added for the board: robot links, memory, flash, the log, and downloads of the stored map files.

The web app's settings page credits the port and links here, so people find these docs instead of upstream's Docker setup.

## What's in it

Every Gen4 route the 1.1.1 web app uses is there, with upstream's JSON, status codes and error messages:

- robots: the list, live state over both event streams (`/api/events` and `/api/robot/<serial>/connect`), renaming, and every robot command (start, pause, resume, stop, dock, find me, schedule, settings, factory reset)
- runs: every `maps.create` upload is stored as a floor plan and a run record, like upstream; the runs list and converted run maps work as they do there
- maps: use and unuse, rename, no-go lines, no-go zones, cleaning zones, promote and demote
- server: `/api/server`, `/api/cert`, `/api/log`, `/api/log/full`, and the same `_vacuula._tcp` mDNS record upstream announces

### Where it differs from upstream

- Gen4 only. D3 to D7 need TLS 1.0, which the ESP32's TLS library has dropped. Home Assistant ingress doesn't apply either. If enough people ask for Gen3, I'll look at adding it.
- Old runs are pruned when flash runs low, oldest first. Upstream keeps everything forever. Floor plans that are in the maps list or promoted are never pruned.
- Map views are converted when the app opens them instead of being stored as JSON, which saves flash. The bytes come out the same, except for a map whose metadata has a number too large for a float: upstream writes `Infinity`, which isn't valid JSON and breaks the map view, and this port leaves that value out. Robots don't write numbers like that.
- It checks more of what it accepts from the network. The full list is under [Security](#security); none of it should change what the web app or a real robot sees.
- Extra pages under `/esp` and `/api/debug/*`.

## Requirements

- An ESP32-S3 with 16 MB of flash and 8 MB of PSRAM (an N16R8 board). That's the one I tested, and it's the one the flasher supports. There are envs for a Seeed XIAO ESP32-S3 (8 MB) and a XIAO ESP32-S3 Plus (16 MB); they compile, but I have never run either on a real board.
- A Neato D8, D9 or D10. PSRAM is required.
- 2.4 GHz Wi-Fi. The ESP32-S3 has no 5 GHz radio.
- A fixed IP for the board, either a DHCP reservation or a static IP. The robot connects to an address.
- The robot trusting the board's TLS certificate, either by reusing your current server's or by installing a new one. See [Pointing a robot at it](#pointing-a-robot-at-it). If your robot isn't set up for any server yet, upstream's README and installer handle the robot side. For a D8, D9 or D10, the installer needs Windows or Linux; its Mac build doesn't support them.
- Chrome, Edge or Opera on a computer, if you want the web flasher (Web Serial). Firefox and Safari can't talk to the board.
- You, the user :3

The board I tested on is [this one](https://www.amazon.com/dp/B0CKXJKQ1F). Not an affiliate link; it was just whatever N16R8 was cheapest and fastest to ship to me at the time. Other ESP32-S3 N16R8 boards should work too. The one thing that varies between them is where the RGB LED is wired (see [Status lights](#status-lights)).

## Flashing it

A board can be set up two ways. The web flasher needs nothing installed and writes a release build plus your settings; building it yourself compiles your settings in. Settings in the board's partition win over compiled-in ones, so the two can be mixed.

### The web flasher

The flasher is a plain static page in `flasher/`. The public copy is at <https://aegisx86.github.io/vacuula-ESP32/>. It talks to the board over Web Serial, flashes a release build (no Wi-Fi password, private key or anything else private compiled in) and writes your Wi-Fi details, board name, timezone and certificate to the board's settings partition. It shows what it's going to write before it writes anything, and it warns if the board has less than 8 MB of PSRAM. Boards with less flash just have no firmware to offer.

- **Install** erases the chip, then writes the bootloader, partition table, app and settings. Use this on a new board.
- **Update the firmware** writes the firmware and keeps the settings, robots, maps and runs. It only offers an update when the storage and settings partitions stay in the same place; otherwise it says so instead of losing your data.
- **Change the settings** or **Erase the settings** leave the firmware and your robots, maps and runs alone.
- **Erase everything** wipes the chip.

The page loads nothing from other sites, stores nothing, and sends nothing anywhere. The Wi-Fi password and the certificate's private key go from the form to the board. It makes the certificate in the browser; if you save a backup of it, that file holds the private key, so keep it somewhere private.

Brand-new boards often need a press of RST after their first flash. The flasher says so.

To run the flasher from your own computer, from the repo root:

```
pio run -e esp32s3_n16r8_release             # the release firmware
python3 tools/package_release.py             # into flasher/firmware/, with its manifest
cd flasher && npm install && npm run vendor  # esptool-js and x509 into flasher/vendor/
cd ..
python3 -m http.server 8000 --bind 127.0.0.1 --directory flasher
```

Then open `http://localhost:8000`. Web Serial only works on `https://` pages and on `localhost`, which is why the page is served and not opened as a file. `flasher/README.md` has the details. `package_release.py` refuses a build with a private key, Wi-Fi password or OTA password compiled in.

### Building it yourself (VS Code and PlatformIO)

1. Open this folder in VS Code with the PlatformIO extension. The first build downloads the pioarduino platform (Arduino core 3.3 on ESP-IDF 5.5). The official `espressif32` platform is still on Arduino core 2.x and won't build this.
2. Build once. It stops after creating `include/secrets.h`. Fill in your Wi-Fi details and timezone, then build again.
   - `VACUULA_TZ_IANA` is sent to the robot, for example `America/Los_Angeles`.
   - `VACUULA_TZ_POSIX` is for the board's own clock, for example `PST8PDT,M3.2.0,M11.1.0`.
   - Set `STATIC_IP` or give the board a DHCP reservation. The robot connects to a fixed address.
3. On the first build, `scripts/prebuild.py` makes `certs/cert.pem` and `certs/privkey.pem`, matching upstream's `ssl/vacuula.cnf`, and compiles them in. To reuse your current server's certificate so a robot already set up for it keeps working, copy that server's `data/ssl/cert.pem` and `data/ssl/privkey.pem` into `certs/` before building.
4. Pick `esp32s3_n16r8` and upload over USB. If a XIAO isn't detected, hold BOOT while plugging it in. The serial monitor (115200 baud) ends with a line like `ready: point your robot at 192.168.1.50 port 3443, web UI at http://192.168.1.50/`.

`esp32s3_n16r8_release` is the env the flasher uses. It ignores `secrets.h` and `certs/` entirely, so it has nothing compiled in and needs the settings partition.

## Settings

What makes one board different from another: the Wi-Fi network and password, the board's name, a static IP, extra host names, the timezone, the OTA password (only used by builds with OTA) and the TLS certificate the robots see. The firmware reads them at boot from a 64 KB `settings` partition and falls back to what was compiled in (`include/secrets.h` and `certs/`) for anything the partition leaves out.

The format is a 16-byte header and a JSON object, described in `src/core/settings.h`. A damaged image, or one with a single bad value, is not used at all; the /esp page and the boot log say why. `tools/make_settings.py` writes an image from your `secrets.h` and `certs/` or from the command line, and shows what's in one without its secrets:

```
python3 tools/make_settings.py --from-secrets include/secrets.h --certs certs -o settings.bin
python3 -m esptool --chip esp32s3 --port <PORT> write-flash 0x600000 settings.bin   # 0x500000 on 8 MB boards
```

To erase the settings, hold BOOT for 10 seconds while the board is running. After a second the light blinks white fast; let go before 10 seconds and nothing happens. The board then restarts with whatever was compiled in, or, on a release build, waits for new settings with a slow magenta blink. It takes a hand on the board, so nobody on the network can knock it offline with a request.

The Arduino Wi-Fi library normally keeps its own copy of the Wi-Fi password in NVS, where erasing the settings partition wouldn't reach it. 0.4.0 turns that off, and on its first boot removes the copy earlier versions left there.

## Pointing a robot at it

The robot has to trust the board's certificate and connect to `<board IP>:3443`.

Trust is automatic if you reused your old server's certificate (building it yourself with your old `certs/`). Otherwise install the board's certificate on the robot the way you did for your current server: with upstream's installer, or by hand as root. If you set the board up with the web flasher, you don't have a `certs/cert.pem` on your computer; the board serves it at `http://<board IP>/api/cert`, and the flasher can save a backup of it when it's made.

### Getting the robot to find the board

Upstream's installer sets the robot up to look for `vacuula.local`, and the board's default name is `vacuula-esp`:

- If you don't have another Vacuula server on your network, set the board's name to `vacuula` in the flasher and use the installer as it is.
- If you keep `vacuula-esp`, `vacuula.local` won't resolve, and the robot falls back to the board's IP address. That can take a few minutes the first time.
- If another Vacuula server is already on the network, type the board's IP address into the installer.

A good first connection logs `TLS up`, then `logged in`, then `identified as`. The robot then shows up in the app. Point one robot at one server at a time. The default `vacuula-esp` hostname is deliberate, so the board doesn't fight an existing Vacuula server over mDNS.

If it doesn't connect:

- `TLS handshake ... failed: -0x....` means the certificate isn't trusted or no cipher suite matched. The robot's own logs (as root) usually say which.
- Nothing in the log at all: check the IP and port 3443, and that both devices are on the same network.
- `clock not synced`: the board can't reach NTP. The robot needs `pool.ntp.org` too, same as with upstream.
- `serial number has characters this server doesn't accept`: the robot's serial is used as a folder name, so only letters, digits, `.`, `_` and `-` are allowed. Open an issue with the serial from the log.

## Status lights

Boards with LEDs show what the server is doing. Software can't tell whether an LED is fitted, so each env in `platformio.ini` lists its board's LEDs; an env that lists none has dark lights.

| Light | Meaning |
|---|---|
| RGB dim white | starting up |
| RGB blue, blinking | connecting to Wi-Fi, or Wi-Fi lost |
| RGB amber | ready, no robot connected |
| RGB green | at least one robot connected |
| RGB red, blinking | fault: no PSRAM, or the flash can't be mounted |
| RGB magenta, slow blink | no Wi-Fi settings yet: write them with the web flasher |
| RGB white, fast blink | BOOT is held: keep holding to erase the settings |
| RX / TX | flash on traffic to or from a robot; at least every 30 s while one is connected |

On the N16R8 env: RGB LED on GPIO48, TX/RX on GPIO43/44. DevKitC-1 v1.1 boards have the RGB LED on GPIO38 instead, and some clones need their "RGB" solder jumper closed. GPIO43/44 are only free because the console runs over native USB, so the build stops if you turn that off without removing the two LED pins. On many boards GPIO44 is also driven by the USB-serial chip, so lighting the RX LED briefly pulls against it; leave `STATUS_RX_LED_PIN` out and the TX LED shows traffic both ways.

The XIAO's single LED (GPIO21) blinks slowly while connecting, blips every 2 seconds while waiting for a robot, blips on robot traffic once one is connected, stays dark otherwise, and blinks fast on a fault.

Set `STATUS_LIGHTS` to 0 in `secrets.h` to keep them all dark, or lower `STATUS_LED_BRIGHTNESS`.

## Memory

The ESP32-S3 has two kinds of RAM. About 320 KB of internal RAM is shared by everything, Wi-Fi and thread stacks included, and none of that can live anywhere else. The 8 MB of PSRAM holds the server's data: robot packets, maps while they're converted or promoted, the stored run index, the log, recent robot events and the queues of the live-update streams.

It also holds the robots' TLS sessions, from 0.3.3 on. The Arduino core puts those in internal RAM, about 45 KB per robot, and with two robots their extra connections at boot ran out of it. The firmware now points mbedTLS at PSRAM when it starts, with internal RAM as the fallback; the /esp page's "TLS memory" row says which one is in use.

When internal RAM runs low, new work is turned away rather than started: a robot connecting gets disconnected and tries again shortly, and a request gets "server busy". Refusing is recoverable; running out of internal RAM may not be. The thresholds are in `include/config.h` under "Internal RAM reserve".

A run upload takes about 30 KB, opening a map about 50 KB, and promoting a floor plan peaks around 1 MB of PSRAM. A run keeps two maps, the floor and the path; 38 KB for both is what a small apartment produces. That works out to about 265 runs on a 16 MB board and about 75 on an 8 MB one. The firmware is 1.3 to 1.6 MB including the 280 KB gzipped web app, which fits the two app slots on both layouts.

The /esp page shows free internal RAM, the lowest it has been since boot and its largest free block. Once each kind of thread has run, it also shows the least free stack each one has had, which is what the stack sizes in `config.h` should eventually be tuned from.

## Status / honesty section

I ran this for about a month before 0.4.1 came out, with a D9 and a D10: both together on one board for the early testing, then the D9 on my board at home and the D10 on a second board somewhere else. Both have been steady. One board went almost 25 hours without losing the robot once, a 64 KB floor map (the largest so far) saved in 1.2 seconds, and free memory didn't move during a clean. The things I can't say the same about:

- The XIAO and 8 MB builds have never run on a real board. They compile and pass the host tests, nothing more. Use the N16R8.
- Updates over Wi-Fi are not in this release. See below.
- Wi-Fi sometimes gives up at boot until RST is pressed. The board restarts itself after 15 minutes, so I left it.
- Up to 3 robots can be connected at once. Two, a D9 and a D10, have been tested together.
- The network stack has 16 sockets and the web server keeps 7 of them. Each open tab of the app holds two event streams, and opening a fifth stream closes the oldest one. With more than two tabs open the tabs take turns, and live updates in the extra tabs can lag by a few seconds.
- The Pillow port is compiled with `-ffp-contract=off` so float rounding matches Pillow's. The ESP32's maths library could in theory round a trig result differently from a PC's in the last bit, which would move a no-go edge by one pixel at most.
- Robot requests other than `maps.create` are logged and not answered. Upstream doesn't answer them yet either.
- Log lines go out on the USB serial port from a thread of their own. If the port is open on a PC but nothing is reading it, lines are skipped there (the console says how many) instead of stalling the server; `/api/log` keeps all of them.

### Updates over Wi-Fi

Not in this release. The code is there, but it has never worked on a board, so it's switched off (`VACUULA_OTA` in `include/config.h`). My one test failed: the board accepted the password and then couldn't connect back to my PC to fetch the update. I never got back to it. Update over USB with the web flasher instead; "Update the firmware" keeps the settings, robots, maps and runs. A board with an OTA password in its settings says in its log that the password isn't used.

To try it anyway, build with `-DVACUULA_OTA=1` and set a password, as `OTA_PASSWORD` in `secrets.h` or `ota_password` in the settings partition. Without a password the firmware still won't start the update service, since anyone on your network could then flash their own firmware onto the board, and the build refuses a password shorter than 8 characters or the example value. Flash that build over USB once, then upload with an env like this one (`scripts/prebuild.py` passes the password from `secrets.h` to espota):

```ini
[env:esp32s3_n16r8_ota]
extends = env:esp32s3_n16r8
build_flags = ${env:esp32s3_n16r8.build_flags} -DVACUULA_OTA=1
upload_protocol = espota
upload_port = 192.168.1.50   ; the board's IP address
```

The upload works the other way round from what you might expect. Once the password is accepted, the board connects back to your computer and downloads the firmware from it. If espota says `Authenticating... OK` and then `No response from device`, that connection is being blocked: usually by the computer's firewall, or by the router when the board and computer are on different networks (an IoT VLAN, say, or client isolation on the Wi-Fi). espota picks a new port each time; `--host_port=11806` in `upload_flags` fixes it, so one firewall rule for inbound TCP on that port is enough.

## Issues

If something breaks or acts weird, please open an issue on this repo. Tell me what happened, what the robot and the board were doing at the time, and what the log says (the /esp page has it, and the serial monitor output from a bad boot helps). Real robots found nearly every serious problem in this port; the simulated one never opened extra connections, filled the memory or tripped the watchdog, so a bug report from a real board is exactly what I want.

Issues are the best way to reach me. And the Gen3 question: D3 to D7 need TLS 1.0, which the ESP32's TLS library dropped, but if there's enough demand, I'll add support for Gen3 robots. Say so in an issue.

## Security

Upstream trusts its network. This board sits on the same network as everything else in the house, so it checks more. All of it is covered by `tests/hostile.py`.

Web API:

- Requests must name the board in their `Host` header: an IP address, a single-label name like `vacuula-esp`, or a name under `.local`, `.lan`, `.home`, `.home.arpa`, `.internal` or `.localdomain`. Anything else gets 403. This blocks DNS rebinding, where a web page on the internet uses its own DNS name to reach devices on your LAN. If you reach the board through your own domain, add it to `VACUULA_EXTRA_HOSTS` in `secrets.h`, or to Extra host names in the flasher if you set the board up with that.
- Requests that change something (POST, PUT, DELETE) are refused with 403 when they come from a page on another site, judged by the `Origin` and `Sec-Fetch-Site` headers. Tools that send neither, like `curl` and the scripts in `tools/`, still work.
- No CORS headers are sent, so other sites can't read the API's answers. The web app is served from the board itself and doesn't need them.
- Request bodies are capped at 64 KB (512 KB for the map converter check) and refused before they are read. Command bodies must be strict JSON, because they are forwarded to the robot. Names are capped at 128 characters, boundary lists at 64 shapes of 512 corners.
- Slow requests and event streams run on a fixed number of worker threads. Robot commands take no thread while the robot answers; up to 12 wait at once, and past that a command gets "try again" before it is sent. A client that stalls mid-upload is dropped after 30 seconds.

Robot port:

- A connection gets 30 seconds to log in and may send at most 16 KB before it has. Its first message must be the login, with a serial made of plain characters. Until then it can't reserve memory or appear anywhere.
- Logged-in robots may send packets up to 6 MB (upstream allows 10 MB). Every message is checked as strict JSON before it's used or passed on, so a robot can't inject lines into the web app's event stream.
- Stored maps are limited to 1 MB compressed and 4096 by 4096 pixels. Decompression stops after the last row, so a decompression bomb costs nothing.
- At most 16 robots are remembered. Anything on the network can claim to be a robot (the protocol has no real authentication, upstream included), and this stops made-up serials from filling the list.

What it can't protect against:

- The web UI has no login, like upstream. Anyone who can reach the board on your network can drive your robots. Keep it on a network you trust.
- The Wi-Fi password and the TLS private key are stored unencrypted in flash, in the settings partition or compiled into the firmware. Someone with the board in hand can read them out. Holding BOOT for 10 seconds erases the settings partition; compiled-in settings only go away by flashing a release build. Don't share your `.bin` files, `settings.bin` or `certs/`. Release builds are safe to share: they contain neither.

## AI disclaimer

Yes, I used Claude Opus 5.5 to port most of this code over from upstream. I decided what to build, picked the board, ran it on real robots, and read through the code myself; I fixed the security and stability problems I found along the way, and beat on it with the comparison tests, the attack tests and fuzzing under sanitizers before trusting it. I can't promise it's 100% stable. Every piece of code has bugs, and a month of running it at home isn't a lifetime. What I can tell you is that the two boards ran it, mostly on 0.4.0, for that whole month without anything going wrong that isn't written down above.

If you strongly hate AI, or it just isn't your jam, this repo probably isn't for you. Upstream Vacuula runs on a Raspberry Pi or in Docker and is by Philip and Jairo. Go look.

## Testing without hardware

`src/core/` is portable C++17 (mbedTLS 3.6, POSIX sockets, `std::thread`) and builds on Linux or macOS with a small HTTP front end. `host/fake_robot.py` simulates a D9 over real TLS: state, events, cleaning cycles with run uploads, schedule, settings and promote.

```bash
# mbedTLS 3.6 (same as the ESP32 core) and ArduinoJson 7
git clone --depth 1 --branch v3.6.7 --recurse-submodules https://github.com/Mbed-TLS/mbedtls.git /tmp/mbedtls
cmake -S /tmp/mbedtls -B /tmp/mbedtls/build -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF -DCMAKE_INSTALL_PREFIX=/tmp/mbedtls/install
cmake --build /tmp/mbedtls/build --target install -j
git clone --depth 1 https://github.com/bblanchon/ArduinoJson.git /tmp/ArduinoJson

python3 scripts/prebuild.py                        # certificate and generated headers, including the web app
cmake -S host -B build-host -DMBEDTLS_ROOT=/tmp/mbedtls/install -DARDUINOJSON_INCLUDE=/tmp/ArduinoJson/src
cmake --build build-host -j
./build-host/vacuula_host                          # robot port 3443, web on http://localhost:8080
python3 host/fake_robot.py --maps --duration 600   # another terminal, then open http://localhost:8080
```

The comparison tests run upstream's Python next to this code. They need a checkout of upstream plus numpy and Pillow:

```bash
python3 tests/compare_mapconv.py build-host/tool_mapconv <vacuula>/server/src/vacuula_server/gen4/map_utils.py /tmp/mc
python3 tests/compare_raster.py  build-host/tool_raster 400
python3 tests/api_e2e.py         build-host <vacuula> /tmp/e2e
python3 tests/fuzz_json_diff.py  build-host/fuzz_core 30000
```

What comes out of them:

- `floormap.json` and `runmap.json` match upstream `map_utils.py` byte for byte, 12 of 12 test maps, including odd metadata, CRLF headers, rescaled and 16-bit maps.
- No-go and zone drawing matches Pillow 12.2 pixel for pixel, 400 of 400 random lines and zones.
- The promote payload matches upstream `gen4/app.py` byte for byte, and the promote image compressor unpacks the same under zlib and miniz on 3,000 random streams plus the fuzzer.
- API responses match upstream 1.1.1 on 56 of 56 checks, including many robot commands at once. JSON handling matches Python's `json` module on 90,000 random documents.
- Upstream's web app was driven in Chromium against a simulated D9, every page, with no errors.
- `tests/hostile.py` passes 61 of 61 attack checks. `tests/settings_test.py` passes 26 of 26 checks on good, damaged, bad and blank images. `host/fuzz.cpp` ran 180,000 rounds under AddressSanitizer and UBSan with no errors, and the API tests under ThreadSanitizer found no data races.

For memory errors, build a second copy with sanitizers and run the fuzz harness and attack tests against it:

```bash
cmake -S host -B build-asan -DVACUULA_SANITIZE=ON -DMBEDTLS_ROOT=/tmp/mbedtls/install -DARDUINOJSON_INCLUDE=/tmp/ArduinoJson/src
cmake --build build-asan -j
./build-asan/fuzz_core 60000
python3 tests/hostile.py build-asan/vacuula_host /tmp/hostile
```

`tools/check_maps.py` is for your own runs. It sends the `.pgm.nz` files from your existing server's run folders to the board on your LAN and compares the result with upstream's `floormap.json` and `runmap.json`. It prints pass or fail only, and nothing leaves your network.

```bash
python3 tools/check_maps.py http://vacuula-esp.local /var/lib/docker/volumes/<...>/_data/uploads/maps/<serial>
```

`tools/inspect_run.py` shows what's inside a run folder, also locally.

## Code tour

About 9,200 lines of firmware, 4,200 of tests and PC tools, and 2,500 for the flasher. One rule I set for the code: comments explain the why behind things.

```
platformio.ini         envs for XIAO S3, S3 Plus and generic N16R8 boards (pinned pioarduino platform)
partitions/            8 MB and 16 MB layouts: two app slots and LittleFS
include/               config.h (limits and defaults), secrets.example.h
scripts/prebuild.py    secrets check, certificate, embeds the certificate, /esp page and web app;
                       release builds leave out secrets.h and certs/
scripts/certificate.py the robot-facing TLS certificate (shared with tools/make_settings.py)
webapp/                upstream web app build (1.1.1), gzipped into the firmware
web/index.html         the /esp diagnostics page
src/main.cpp           Wi-Fi, NTP, mDNS, startup (and OTA, when built in)
src/esp32/             ESP32 layer: ROM inflater, PSRAM, the esp_http_server front end, status lights
src/core/              the portable server:
  gen4_server          robot TLS link and protocol (upstream gen4/init.py and handlers.py)
  api                  HTTP routes and request checks (upstream handlers/*.py and gen4/app.py)
  store                floor plans, runs, boundaries, map files, pruning
  mapconv              maps to floormap/runmap JSON (upstream gen4/map_utils.py)
  pildraw              Pillow drawing port for no-go lines and zones
  promote              promote and demote
  rle_deflate          fast zlib compressor for the mostly-empty images promote sends
  jsonx                strict JSON checks and Python-identical JSON output
  sse                  event streams
  waiting              robot commands parked until the robot answers
  settings             the settings partition, with the compiled-in fallback
host/                  Linux build, fake_robot.py, fuzz harness, dev tools (tool_settings is the
                       firmware's settings parser, for the flasher's tests)
tests/                 comparisons against upstream, attack tests; tests/flasher/ for the flasher
tools/                 make_settings.py, inspect_run.py, check_maps.py, package_release.py, make_timezones.py
flasher/               the web flasher: plain HTML, CSS and JavaScript modules, see its README
```

`webapp/` is upstream's build, untouched. `scripts/prebuild.py` gzips it into the firmware and adds a small script to `index.html` for the port credit. `webapp/README.md` says how to update it to another upstream release.

## Credits

- ESP32 port and web flasher by Aigis (P.R_Aigis), 2026: https://github.com/AegisX86
- Vacuula, the server, web app and protocol this is ported from, by Philip and Jairo: https://github.com/vacuula/vacuula
- The bundled web app is upstream Vacuula 1.1.1, unchanged.
- Built on the pioarduino platform (Arduino core 3.3 on ESP-IDF 5.5), with [ArduinoJson](https://github.com/bblanchon/ArduinoJson) by bblanchon and mbedTLS.
- The flasher bundles [esptool-js](https://github.com/espressif/esptool-js) by Espressif and [@peculiar/x509](https://github.com/PeculiarVentures/x509); licences for everything inside them are published with the flasher page, at `vendor/licenses/`.
- `src/core/pildraw.cpp` is ported from [Pillow](https://github.com/python-pillow/Pillow) under the MIT-CMU licence; its notice is kept in that file.

## License

AGPL-3.0, like upstream Vacuula, which this is derived from (`LICENSE`). If you run a modified version for others over a network, you must offer them the source. `webapp/` is upstream's own build.
