/*
 * Flasher tests: the page, end to end, against a pretend board
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 *   node --test "tests/flasher/*.test.mjs"
 *
 * Drives index.html in Chromium (Playwright) with fake-serial.js and
 * fake-esptool.js in place of the browser's serial port and esptool-js,
 * so each choice can be checked by what ends up in the pretend flash.
 * The firmware package is made by tools/package_release.py from a
 * pretend build, so the packager and the page are tested together.
 *
 * Needs Playwright with Chromium (PLAYWRIGHT_MODULE can point at its
 * index.mjs), flasher/vendor/x509.js, and Python 3. With
 * VACUULA_HOST_BUILD set, the settings written are also read by the
 * firmware's own parser. SCREENSHOTS=<folder> saves a picture per step.
 */
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { cpSync, existsSync, mkdirSync, mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import { createServer } from "node:http";
import { tmpdir } from "node:os";
import { dirname, extname, join, normalize, resolve } from "node:path";
import { after, before, describe, test } from "node:test";
import { fileURLToPath } from "node:url";

import { buildPartition, readPartition } from "../../flasher/js/settings.js";

const here = dirname(fileURLToPath(import.meta.url));
const root = resolve(here, "..", "..");
const flasher = join(root, "flasher");
const hostBuild = process.env.VACUULA_HOST_BUILD ? resolve(process.env.VACUULA_HOST_BUILD) : null;
const screenshots = process.env.SCREENSHOTS ? resolve(process.env.SCREENSHOTS) : null;

let playwright = null;
try {
  playwright = await import(process.env.PLAYWRIGHT_MODULE ?? "playwright");
} catch {
  // Skipped below
}
const skip =
  (!playwright && "Playwright not found (npm install --no-save playwright && npx playwright install chromium)") ||
  (!existsSync(join(flasher, "vendor", "x509.js")) && "flasher/vendor/x509.js missing (npm run vendor in flasher/)");

// ---------------------------------------------------------------------------
//   A firmware package, made by the real packager from a pretend build
// ---------------------------------------------------------------------------

function makePackage() {
  const work = mkdtempSync(join(tmpdir(), "vacuula-package-"));
  const repo = join(work, "repo");
  for (const folder of ["tools", "include", "scripts"]) cpSync(join(root, folder), join(repo, folder), { recursive: true });
  // Not the user's secrets.h: the packager would (rightly) look for them in the build
  execFileSync("rm", ["-f", join(repo, "include", "secrets.h")]);
  const build = join(repo, ".pio", "build", "esp32s3_n16r8_release");
  const core = join(work, "platformio");
  const partitions = join(core, "packages", "framework-arduinoespressif32", "tools", "partitions");
  mkdirSync(build, { recursive: true });
  mkdirSync(partitions, { recursive: true });
  const filled = (size, first) => {
    const data = new Uint8Array(size);
    for (let index = 0; index < size; index++) data[index] = (index * 7919 + 13) & 0xff;
    data[0] = first;
    return data;
  };
  writeFileSync(join(build, "bootloader.bin"), filled(20000, 0xe9));
  // Real builds have mbedTLS's key headers in them as text (each followed by
  // a zero byte); the packager must tell those from a compiled-in key
  const mbedtlsText = new TextEncoder().encode("-----BEGIN RSA PRIVATE KEY-----\0-----BEGIN EC PRIVATE KEY-----\0-----BEGIN PRIVATE KEY-----\0");
  writeFileSync(join(build, "firmware.bin"), Buffer.concat([filled(1200000, 0xe9), mbedtlsText]));
  writeFileSync(join(build, "partitions.bin"), readFileSync(join(here, "partitions-0.4-16MB.bin")));
  writeFileSync(join(partitions, "boot_app0.bin"), new Uint8Array(8192).fill(0xff).fill(0, 0, 32));
  execFileSync("python3", [join(repo, "tools", "package_release.py")], { env: { ...process.env, PLATFORMIO_CORE_DIR: core } });
  return join(repo, "flasher", "firmware");
}

// ---------------------------------------------------------------------------
//   The page's files, with the pretend esptool-js and the package
// ---------------------------------------------------------------------------

const TYPES = { ".html": "text/html", ".css": "text/css", ".js": "text/javascript", ".json": "application/json", ".bin": "application/octet-stream" };

function serve(firmware) {
  const server = createServer((request, response) => {
    const path = normalize(decodeURIComponent(new URL(request.url, "http://x").pathname));
    let file;
    if (path === "/") file = join(flasher, "index.html");
    else if (path === "/vendor/esptool.js") file = join(here, "fake-esptool.js");
    else if (path.startsWith("/firmware/")) file = join(firmware, path.slice("/firmware/".length));
    else file = join(flasher, path);
    if (!file.startsWith(flasher) && !file.startsWith(firmware) && !file.startsWith(here)) file = null;
    if (!file || !existsSync(file)) {
      response.writeHead(404).end();
      return;
    }
    response.writeHead(200, { "Content-Type": TYPES[extname(file)] ?? "text/plain" }).end(readFileSync(file));
  });
  return new Promise((done) => server.listen(0, "127.0.0.1", () => done(server)));
}

// ---------------------------------------------------------------------------
//   Board contents for each test
// ---------------------------------------------------------------------------

const table04 = readFileSync(join(here, "partitions-0.4-16MB.bin"));
const table03 = readFileSync(join(here, "partitions-0.3-16MB.bin"));
const STORAGE = 0x610000;
const SETTINGS = 0x600000;
const storagePattern = Buffer.from("robots, maps and runs live here ".repeat(2048));

const BOOT_LINES = [
  "ESP-ROM:esp32s3-20210327",
  "\x1b[0;32m00:00:01 I main: Vacuula ESP32 0.4.0 (Gen4 robots), compatible with Vacuula 1.1.1\x1b[0m",
  "00:00:01 I settings: using the settings partition",
  "00:00:01 I main: connecting to Wi-Fi 'Home'...",
  "00:00:03 I main: Wi-Fi up: ip 10.0.0.50, rssi -48 dBm",
  "00:00:03 I main: ready: point your robot at 10.0.0.50 port 3443, web UI at http://10.0.0.50/",
];

const EXISTING = {
  wifi_ssid: "Home",
  wifi_password: "correct horse",
  hostname: "kitchen",
  timezone: "Europe/Berlin",
  timezone_posix: "CET-1CEST,M3.5.0,M10.5.0/3",
  tls_certificate: "-----BEGIN CERTIFICATE-----\nMIIBold\n-----END CERTIFICATE-----\n",
  tls_private_key: "-----BEGIN PRIVATE KEY-----\nMIIEold\n-----END PRIVATE KEY-----\n",
};

/** The board as 0.4.0 leaves it: table, storage, and (optionally) settings. */
function board04(settings = EXISTING) {
  const regions = [
    [0x8000, table04],
    [STORAGE, storagePattern],
  ];
  if (settings) regions.push([SETTINGS, buildPartition(settings)]);
  return regions;
}

/** The board as 0.3.x left it: old table, an app over where settings now go. */
function board03() {
  return [
    [0x8000, table03],
    [SETTINGS, new Uint8Array(0x10000).fill(0x5a)], // the end of the old second app slot
    [STORAGE, storagePattern],
  ];
}

// ---------------------------------------------------------------------------
//   Tests
// ---------------------------------------------------------------------------

describe("the flasher page", { skip }, () => {
  let server;
  let browser;
  let address;
  const pageErrors = [];

  before(async () => {
    server = await serve(makePackage());
    address = `http://localhost:${server.address().port}/`;
    browser = await playwright.chromium.launch();
  });

  after(async () => {
    await browser?.close();
    server?.close();
  });

  /** A page with the pretend board, holding [offset, bytes] regions. */
  async function open(regions = [], boardOptions = {}) {
    const context = await browser.newContext({ acceptDownloads: true, timezoneId: "America/Los_Angeles" });
    const page = await context.newPage();
    page.on("pageerror", (error) => pageErrors.push(String(error)));
    page.on("console", (message) => {
      if (message.type() === "error") pageErrors.push(message.text());
    });
    page.on("request", (request) => {
      const url = request.url();
      if (!url.startsWith(address) && !url.startsWith("blob:")) pageErrors.push(`request to ${url}`);
    });
    await page.addInitScript({ path: join(here, "fake-serial.js") });
    await page.goto(address);
    await page.evaluate(
      ({ regions, options }) => {
        for (const [offset, base64] of regions) {
          window.fakeBoard.flash.set(Uint8Array.from(atob(base64), (char) => char.charCodeAt(0)), offset);
        }
        Object.assign(window.fakeBoard, options);
      },
      {
        regions: regions.map(([offset, bytes]) => [offset, Buffer.from(bytes).toString("base64")]),
        options: { bootLines: BOOT_LINES, ...boardOptions },
      },
    );
    return page;
  }

  async function flash(page, offset, size) {
    const base64 = await page.evaluate(
      ({ offset, size }) => {
        const bytes = window.fakeBoard.flash.subarray(offset, offset + size);
        let text = "";
        for (let index = 0; index < bytes.length; index += 0x8000) {
          text += String.fromCharCode(...bytes.subarray(index, index + 0x8000));
        }
        return btoa(text);
      },
      { offset, size },
    );
    return new Uint8Array(Buffer.from(base64, "base64"));
  }

  const fakeBoard = (page) => page.evaluate(() => ({ ...window.fakeBoard, flash: null, ports: null }));

  async function snap(page, name) {
    if (!screenshots) return;
    mkdirSync(screenshots, { recursive: true });
    await page.screenshot({ path: join(screenshots, `${name}.png`), fullPage: true });
  }

  async function connect(page) {
    await page.click("#connect");
    await page.waitForSelector("#step-board:not([hidden])");
  }

  async function choose(page, action) {
    await page.check(`#actions input[value="${action}"]`);
    await page.click("#choose-action");
  }

  async function writeAndWait(page, { confirm = false } = {}) {
    await page.waitForSelector("#step-write:not([hidden])");
    if (confirm) {
      assert.equal(await page.isDisabled("#write-start"), true, "Write waits for the confirmation");
      await page.check("#write-confirm");
    }
    await page.click("#write-start");
    await page.waitForSelector("#step-done:not([hidden])");
  }

  /** The settings the firmware would read from the pretend flash. */
  async function writtenSettings(page) {
    const image = await flash(page, SETTINGS, 0x10000);
    if (hostBuild) {
      const path = join(mkdtempSync(join(tmpdir(), "vacuula-written-")), "settings.bin");
      writeFileSync(path, image);
      const verdict = execFileSync(join(hostBuild, "tool_settings"), [path], { encoding: "utf8" });
      assert.match(verdict, /^= valid$/m, "the firmware's parser accepts what was written");
    }
    const result = readPartition(image);
    assert.equal(result.state, "valid", result.problem);
    return result.settings;
  }

  test("install on a blank board", async () => {
    const page = await open();
    await snap(page, "1-connect");
    assert.match(await page.textContent("footer"), /Aigis \(P\.R_Aigis\)/);
    assert.equal(await page.getAttribute('footer a[href="https://github.com/AegisX86"]', "rel"), "noopener");
    await connect(page);
    assert.match(await page.textContent("#board-facts"), /nothing \(no partition table\)/);
    assert.match(await page.textContent("#board-facts"), /PSRAM8 MB/);
    assert.equal(await page.isVisible("#board-warning"), false, "no warning on a board that fits");
    assert.equal(await page.isDisabled('#actions input[value="update"]'), true);
    assert.equal(await page.isChecked('#actions input[value="install"]'), true, "install is the default");
    await snap(page, "2-board");
    await choose(page, "install");

    // Defaults: the firmware's name, this computer's timezone, a new certificate
    assert.equal(await page.inputValue("input[name=hostname]"), "vacuula-esp");
    assert.equal(await page.inputValue("select[name=timezone]"), "America/Los_Angeles");
    assert.equal(await page.isChecked("input[name=certificate_source][value=new]"), true);
    assert.equal(await page.isDisabled("input[name=certificate_source][value=keep]"), true);
    await page.fill("input[name=wifi_ssid]", "Home");
    await page.fill("input[name=wifi_password]", "correct horse");
    await snap(page, "3-settings");
    await page.click("#settings-form button[type=submit]");
    await page.waitForSelector("#step-write:not([hidden])");
    const plan = await page.textContent("#write-list");
    assert.match(plan, /Erase the whole flash/);
    for (const where of ["at 0x0,", "at 0x8000,", "at 0xE000,", "at 0x10000,", "at 0x600000,"]) assert.ok(plan.includes(where), where);
    await snap(page, "4-write");
    await writeAndWait(page, { confirm: true });

    await page.waitForSelector("#done-address:not([hidden])");
    assert.equal(await page.getAttribute("#done-link", "href"), "http://10.0.0.50/");
    assert.equal(await page.textContent("#done-alias"), "or http://vacuula-esp.local/");
    assert.equal(await page.isVisible("#step-write"), false, "only the result is shown once done");
    assert.match(await page.textContent("#done-status"), /Ready\. Point your robots at 10\.0\.0\.50, port 3443/);
    assert.match(await page.textContent("#boot-log"), /Wi-Fi up/);
    assert.doesNotMatch(await page.textContent("#boot-log"), /\x1b/, "colour codes are dropped");
    await snap(page, "5-done");

    const state = await fakeBoard(page);
    assert.equal(state.erases, 1);
    assert.deepEqual(state.writes.map((write) => write.address), [0x0, 0x8000, 0xe000, 0x10000, 0x600000]);
    assert.equal(state.restarts, 1, "restarted once; found the board again on its new USB port");
    assert.deepEqual(await flash(page, 0x8000, table04.length), new Uint8Array(table04));
    const settings = await writtenSettings(page);
    assert.equal(settings.wifi_ssid, "Home");
    assert.equal(settings.wifi_password, "correct horse");
    assert.equal(settings.timezone_posix, "PST8PDT,M3.2.0,M11.1.0");
    assert.match(settings.tls_certificate, /^-----BEGIN CERTIFICATE-----/);
    assert.match(settings.tls_private_key, /^-----BEGIN PRIVATE KEY-----/);

    // The backup has both, and says what it is
    assert.equal(await page.isVisible("#backup-new"), true);
    const [download] = await Promise.all([page.waitForEvent("download"), page.click("#backup-new")]);
    assert.match(download.suggestedFilename(), /^vacuula-certificate-\d{4}-\d\d-\d\d\.pem$/);
    const backup = readFileSync(await download.path(), "utf8");
    assert.ok(backup.includes(settings.tls_certificate.trim()) && backup.includes(settings.tls_private_key.trim()));
    assert.match(backup, /Keep this file private/);

    await page.click("#start-over");
    assert.equal(await page.isVisible("#step-connect"), true);
    assert.equal(await page.isVisible("#step-done"), false);
    await connect(page); // the board, on its new port, in download mode again
    assert.match(await page.textContent("#board-facts"), /0\.4\.0 layout or newer/);
    await page.context().close();
  });

  test("update a 0.3.x board, keeping its certificate from files", async () => {
    const page = await open(board03());
    await connect(page);
    assert.match(await page.textContent("#board-facts"), /older layout, before 0\.4\.0/);
    assert.equal(await page.isChecked('#actions input[value="update"]'), true, "update is the default");
    assert.equal(await page.isDisabled('#actions input[value="settings"]'), true);
    await choose(page, "update");

    assert.equal(await page.isVisible("#settings-why"), true, "says why an update asks for settings");
    assert.equal(await page.isChecked("input[name=certificate_source][value=files]"), true);
    await page.fill("input[name=wifi_ssid]", "Home");
    await page.fill("input[name=wifi_password]", "correct horse");
    // Continue without files: refused, with the reason under the field
    await page.click("#settings-form button[type=submit]");
    assert.match(await page.textContent('.problem[data-for="certificate_files"]'), /needs a certificate/);

    const python = execFileSync("python3", ["-c", `
import sys, json; sys.path.insert(0, ${JSON.stringify(join(root, "scripts"))})
import certificate; cert, key = certificate.make_certificate("old-board")
print(json.dumps([cert.decode(), key.decode()]))`], { encoding: "utf8" });
    const [certificate, privateKey] = JSON.parse(python);
    await page.setInputFiles("input[name=certificate_files]", [
      { name: "cert.pem", mimeType: "application/x-pem-file", buffer: Buffer.from(certificate) },
      { name: "privkey.pem", mimeType: "application/x-pem-file", buffer: Buffer.from(privateKey) },
    ]);
    await page.waitForSelector("#certificate-files-status.good");
    assert.match(await page.textContent("#certificate-files-status"), /the key matches/);
    await page.click("#settings-form button[type=submit]");
    await page.waitForSelector("#step-write:not([hidden])");
    assert.doesNotMatch(await page.textContent("#write-list"), /Erase/);
    assert.equal(await page.isDisabled("#write-start"), false, "nothing is lost, so no confirmation");
    await writeAndWait(page);
    await page.waitForSelector("#done-address:not([hidden])");

    const state = await fakeBoard(page);
    assert.equal(state.erases, 0);
    assert.deepEqual(state.writes.map((write) => write.address), [0x0, 0x8000, 0xe000, 0x10000, 0x600000]);
    assert.deepEqual(Buffer.from(await flash(page, STORAGE, storagePattern.length)), storagePattern, "storage untouched");
    const settings = await writtenSettings(page);
    assert.equal(settings.tls_certificate, certificate);
    assert.equal(settings.tls_private_key, privateKey);
    assert.equal(await page.isVisible("#backup-new"), false, "no backup offered for the user's own files");
    await page.context().close();
  });

  test("update a 0.4.0 board: firmware only", async () => {
    const page = await open(board04());
    await connect(page);
    assert.match(await page.textContent("#board-facts"), /Wi-Fi "Home", kitchen\.local, certificate/);
    await choose(page, "update");
    await writeAndWait(page); // straight to writing: the settings stay
    const state = await fakeBoard(page);
    assert.deepEqual(state.writes.map((write) => write.address), [0x0, 0x8000, 0xe000, 0x10000]);
    assert.deepEqual(await writtenSettings(page), EXISTING, "settings untouched");
    assert.deepEqual(Buffer.from(await flash(page, STORAGE, storagePattern.length)), storagePattern);
    await page.context().close();
  });

  test("change the settings, keeping the certificate", async () => {
    const page = await open(board04());
    await connect(page);
    await choose(page, "settings");
    // The form shows what the board has
    assert.equal(await page.inputValue("input[name=wifi_ssid]"), "Home");
    assert.equal(await page.inputValue("input[name=wifi_password]"), "correct horse");
    assert.equal(await page.inputValue("input[name=hostname]"), "kitchen");
    assert.equal(await page.inputValue("select[name=timezone]"), "Europe/Berlin");
    assert.equal(await page.isChecked("input[name=certificate_source][value=keep]"), true);

    // A bad name is refused with the firmware's reason, and nothing moves on
    await page.fill("input[name=hostname]", "Kitchen_Vac");
    await page.click("#settings-form button[type=submit]");
    assert.match(await page.textContent('.problem[data-for="hostname"]'), /lower-case letters, digits and dashes/);
    assert.equal(await page.isVisible("#step-write"), false);

    await page.fill("input[name=hostname]", "kitchen-vac");
    assert.equal(await page.isVisible("input[name=static]"), false, "Advanced starts closed when unused");
    await page.click("details.more summary");
    await page.check("input[name=static]");
    await page.fill("input[name=static_ip]", "10.0.0.60");
    await page.click("details.more summary"); // closed again: the problem must open it
    await page.click("#settings-form button[type=submit]");
    assert.match(await page.textContent('.problem[data-for="gateway"]'), /needed with a static IP/);
    assert.equal(await page.isVisible('.problem[data-for="gateway"]'), true, "and in sight");
    await page.fill("input[name=gateway]", "10.0.0.1");
    await page.fill("input[name=subnet]", "255.255.255.0");
    await page.click("#settings-form button[type=submit]");
    await writeAndWait(page);

    const state = await fakeBoard(page);
    assert.deepEqual(state.writes.map((write) => write.address), [0x600000]);
    const settings = await writtenSettings(page);
    assert.equal(settings.hostname, "kitchen-vac");
    assert.equal(settings.static_ip, "10.0.0.60");
    assert.equal(settings.tls_certificate, EXISTING.tls_certificate);
    assert.equal(settings.tls_private_key, EXISTING.tls_private_key);
    await page.context().close();
  });

  test("save a backup of the board's certificate", async () => {
    const page = await open(board04());
    await connect(page);
    const [download] = await Promise.all([page.waitForEvent("download"), page.click("#backup-current")]);
    const backup = readFileSync(await download.path(), "utf8");
    assert.ok(backup.includes(EXISTING.tls_private_key.trim()));
    await page.context().close();
  });

  test("erase the settings", async () => {
    const page = await open(board04());
    await connect(page);
    await choose(page, "erase-settings");
    await writeAndWait(page, { confirm: true });
    assert.ok((await flash(page, SETTINGS, 0x10000)).every((byte) => byte === 0xff));
    assert.deepEqual(Buffer.from(await flash(page, STORAGE, storagePattern.length)), storagePattern);
    await page.context().close();
  });

  test("erase everything", async () => {
    const page = await open(board04());
    await connect(page);
    await choose(page, "erase-all");
    await writeAndWait(page, { confirm: true });
    assert.match(await page.textContent("#done-status"), /The board is empty/);
    const state = await fakeBoard(page);
    assert.equal(state.erases, 1);
    assert.equal(state.restarts, 0);
    assert.ok((await flash(page, 0x8000, 0x1000)).every((byte) => byte === 0xff));
    await page.context().close();
  });

  test("a board on a USB-to-serial chip keeps its port", async () => {
    const page = await open([], { ownUsb: false });
    await connect(page);
    await choose(page, "install");
    await page.fill("input[name=wifi_ssid]", "Home");
    await page.click("#settings-form button[type=submit]");
    await writeAndWait(page, { confirm: true });
    await page.waitForSelector("#done-address:not([hidden])");
    await page.context().close();
  });

  test("a board with too little PSRAM: warned about, and only written after confirming", async () => {
    for (const [psramCode, reported] of [[2, "2 MB"], [0, "none"]]) {
      const page = await open(board04(), { psramCode });
      await connect(page);
      assert.match(await page.textContent("#board-warning"), new RegExp(`needs 8 MB of PSRAM and this board reports ${reported}`));
      await snap(page, `psram-${psramCode}`);
      // An update normally needs no confirmation; here it does
      await choose(page, "update");
      await page.waitForSelector("#step-write:not([hidden])");
      assert.match(await page.textContent("#write-confirm-text"), /^This firmware needs 8 MB/);
      await writeAndWait(page, { confirm: true });
      assert.equal((await fakeBoard(page)).writes.length, 4, "the warning doesn't block it");
      await page.context().close();
    }

    // Install shows both reasons; changing the settings writes no firmware, so neither
    const page = await open(board04(), { psramCode: 0 });
    await connect(page);
    await choose(page, "settings");
    await page.click("#settings-form button[type=submit]");
    await page.waitForSelector("#step-write:not([hidden])");
    assert.equal(await page.isVisible("#write-warning"), false);
    await page.check('#actions input[value="install"]');
    await page.click("#choose-action");
    await page.click("#settings-form button[type=submit]");
    await page.waitForSelector("#step-write:not([hidden])");
    assert.match(await page.textContent("#write-confirm-text"), /^Everything on the board is erased.* This firmware needs 8 MB/);
    await page.context().close();
  });

  test("a board whose PSRAM can't be read is not warned about", async () => {
    const page = await open(board04(), { psramCode: null });
    await connect(page);
    assert.match(await page.textContent("#board-facts"), /PSRAMunknown/);
    assert.equal(await page.isVisible("#board-warning"), false);
    await page.context().close();
  });

  test("a brand-new board that ignores the reset: the page says to press RST, then carries on", async () => {
    const page = await open([], { ignoresReset: true });
    await connect(page);
    await choose(page, "install");
    await page.fill("input[name=wifi_ssid]", "Home");
    await page.click("#settings-form button[type=submit]");
    await writeAndWait(page, { confirm: true });
    await page.waitForSelector("#done-status.warn", { timeout: 15000 });
    assert.match(await page.textContent("#done-status"), /press RST on it/);
    await page.evaluate(() => window.fakeBoard.pressReset());
    await page.waitForSelector("#done-address:not([hidden])", { timeout: 15000 });
    assert.match(await page.textContent("#done-status"), /Ready/);
    await page.context().close();
  });

  test("a board that doesn't answer gets the BOOT and RST advice", async () => {
    const page = await open([], { unresponsive: true });
    await page.click("#connect");
    await page.waitForSelector("#connect-status.bad");
    assert.match(await page.textContent("#connect-status"), /Hold BOOT, tap RST, let go of BOOT/);
    // And connecting again works once it does answer
    await page.evaluate(() => (window.fakeBoard.unresponsive = false));
    await connect(page);
    await page.context().close();
  });

  test("a browser without Web Serial is told so", async () => {
    const context = await browser.newContext();
    const page = await context.newPage();
    // Chromium has Web Serial; take it away, as Firefox and Safari don't have it
    await page.addInitScript(() => delete Navigator.prototype.serial);
    await page.goto(address);
    assert.equal(await page.isVisible("#unsupported"), true);
    assert.equal(await page.isVisible("#step-connect"), false);
    await context.close();
  });

  test("no errors in the page, and nothing loaded from elsewhere", () => {
    assert.deepEqual(pageErrors, []);
  });
});
