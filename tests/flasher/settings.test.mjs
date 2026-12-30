/*
 * Flasher tests: the settings image and partition tables
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 *   node --test "tests/flasher/*.test.mjs"
 *
 * The settings image is checked three ways:
 *   - byte for byte against tools/make_settings.py, the reference writer
 *   - read back from images that writer made
 *   - against the firmware's own parser (host/tool_settings.cpp), on a
 *     few thousand generated settings, good and bad: the flasher must
 *     accept exactly what the board accepts
 * The last needs VACUULA_HOST_BUILD pointing at a host build (see host/).
 */
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { existsSync, mkdtempSync, readFileSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { test } from "node:test";
import { fileURLToPath } from "node:url";

import { hex, parseTable, settingsPartition, storagePartition, updatePlan } from "../../flasher/js/partitions.js";
import {
  PARTITION_BYTES,
  SETTING_KEYS,
  blankPartition,
  buildPartition,
  crc32,
  findProblems,
  readPartition,
} from "../../flasher/js/settings.js";

const here = dirname(fileURLToPath(import.meta.url));
const hostBuild = process.env.VACUULA_HOST_BUILD ? resolve(process.env.VACUULA_HOST_BUILD) : null;
const settingsTool = hostBuild ? join(hostBuild, "tool_settings") : null;

const CERTIFICATE = "-----BEGIN CERTIFICATE-----\nMIIBszCCAVmgAwIBAgIU\n-----END CERTIFICATE-----\n";
const KEY = "-----BEGIN PRIVATE KEY-----\nMIGHAgEAMBMGByqGSM49\n-----END PRIVATE KEY-----\n";

// ---------------------------------------------------------------------------
//   Helpers
// ---------------------------------------------------------------------------

/** Settings images from make_settings.py, one per settings object. */
function pythonImages(list) {
  const folder = mkdtempSync(join(tmpdir(), "vacuula-python-"));
  execFileSync("python3", [join(here, "python_images.py"), folder], { input: JSON.stringify(list) });
  return list.map((_, index) => new Uint8Array(readFileSync(join(folder, `${index}.bin`))));
}

/** An image from any payload bytes, valid or not, without the flasher's checks. */
function rawImage(payload, { magic = "VSET", version = 1, flags = 0, length, crc } = {}) {
  const image = new Uint8Array(PARTITION_BYTES).fill(0xff);
  const view = new DataView(image.buffer);
  image.set(new TextEncoder().encode(magic), 0);
  view.setUint8(4, version);
  view.setUint8(5, flags);
  view.setUint16(6, 0, true);
  view.setUint32(8, length ?? payload.length, true);
  view.setUint32(12, crc ?? crc32(payload), true);
  image.set(payload, 16);
  return image;
}

const jsonImage = (settings) => rawImage(new TextEncoder().encode(JSON.stringify(settings)));

/** What the firmware's parser says about each image: "valid", "blank" or "invalid <why>". */
function firmwareVerdicts(images) {
  const folder = mkdtempSync(join(tmpdir(), "vacuula-images-"));
  const paths = images.map((image, index) => {
    const path = join(folder, `${index}.bin`);
    writeFileSync(path, image);
    return path;
  });
  const verdicts = [];
  // In batches, to stay under the command-line length limit
  for (let start = 0; start < paths.length; start += 500) {
    const output = execFileSync(settingsTool, paths.slice(start, start + 500), { encoding: "utf8" });
    // Verdicts start with "= "; other lines are the firmware's own log
    verdicts.push(...output.split("\n").filter((line) => line.startsWith("= ")).map((line) => line.slice(2)));
  }
  return verdicts;
}

// Values to mix, for each key: ordinary ones and each edge of each rule
const VALUES = {
  wifi_ssid: ["Home", "", "a", "x".repeat(32), "x".repeat(33), "é".repeat(16), "é".repeat(17), " spaces ", "🙂 cafe", "nul\0"],
  wifi_password: [
    "", "short", "1234567", "12345678", "x".repeat(63), "x".repeat(64), "0123456789abcdef".repeat(4),
    "0123456789abcdeg".repeat(4), "tab\there", "ünïcödé!", "é".repeat(31) + "x", "é".repeat(32), " leading",
  ],
  hostname: ["vacuula-esp", "", "a", "-a", "a-", "Upper", "a".repeat(32), "a".repeat(33), "under_score", "x1-2"],
  static_ip: ["", "192.168.1.50", "256.1.1.1", "01.2.3.4", "1.2.3", "1.2.3.4.5", "0.0.0.0", " 1.2.3.4", "1..2.3", "1.2.3.4 "],
  gateway: ["", "192.168.1.1", "300.1.1.1", "a.b.c.d"],
  subnet: ["", "255.255.255.0", "255.255.255.256"],
  dns: ["", "1.1.1.1", "8.8.8"],
  extra_hosts: ["", "vacuum.example.com", "a.b, c.d", "UPPER.example", "a".repeat(255), "a".repeat(256), "x_y.z"],
  timezone: ["Etc/UTC", "", "America/Los_Angeles", "Etc/GMT+5", "Bad Zone", "a".repeat(64), "a".repeat(65), "Zürich"],
  timezone_posix: ["UTC0", "", "PST8PDT,M3.2.0,M11.1.0", "<+05>-5", "has space", "é", "x".repeat(64), "x".repeat(65), "tab\t"],
  ota_password: ["", "1234567", "12345678", "x".repeat(64), "x".repeat(65), "ünï12345", "~!@#$%^&*()"],
  tls_certificate: [CERTIFICATE, "not pem", CERTIFICATE.replace(/\n/g, "\r\n"), CERTIFICATE + "x".repeat(8200), "é" + CERTIFICATE],
  tls_private_key: [KEY, "-----BEGIN ENCRYPTED PRIVATE KEY-----\nabc\n-----END ENCRYPTED PRIVATE KEY-----\n", "-----BEGIN RSA PRIVATE KEY-----\nabc\n-----END RSA PRIVATE KEY-----\n", "no key"],
};

/** A repeatable pseudo-random sequence, so a failure can be run again. */
function randomSource(seed) {
  let value = seed;
  return () => {
    value = (value * 1103515245 + 12345) % 2147483648;
    return value / 2147483648;
  };
}

function generatedSettings(count, seed) {
  const random = randomSource(seed);
  // The first value of each list is a good one; picking it often gives a
  // fair share of fully valid settings
  const pick = (list) => (random() < 0.7 ? list[0] : list[Math.floor(random() * list.length)]);
  const all = [];
  for (let index = 0; index < count; index++) {
    const settings = {};
    for (const key of SETTING_KEYS) if (random() < 0.55) settings[key] = pick(VALUES[key]);
    all.push(settings);
  }
  return all;
}

// ---------------------------------------------------------------------------
//   Against the reference writer
// ---------------------------------------------------------------------------

const ORDINARY = {
  wifi_ssid: "Home Wi-Fi",
  wifi_password: "correct horse",
  hostname: "vacuula-esp",
  static_ip: "192.168.1.50",
  gateway: "192.168.1.1",
  subnet: "255.255.255.0",
  dns: "",
  extra_hosts: "vacuum.example.com",
  timezone: "America/Los_Angeles",
  timezone_posix: "PST8PDT,M3.2.0,M11.1.0",
  ota_password: "",
  tls_certificate: CERTIFICATE,
  tls_private_key: KEY,
};

const AWKWARD = [
  ORDINARY,
  { wifi_ssid: "Café \"quotes\" \\ back", wifi_password: "pässwörd with \"quotes\" and \\", hostname: "a" },
  { wifi_ssid: "🙂🙂🙂🙂🙂🙂🙂🙂", wifi_password: "0123456789abcdef".repeat(4) },
  { wifi_ssid: "x", tls_certificate: CERTIFICATE.replace(/\n/g, "\r\n"), tls_private_key: KEY },
  { timezone: "Etc/GMT+5", timezone_posix: "<-05>5", ota_password: "~!@#$%^&*()_+{}|:<>?" },
  {},
];

test("images match make_settings.py byte for byte", () => {
  const ours = AWKWARD.map(buildPartition);
  const theirs = pythonImages(AWKWARD);
  for (const [index, image] of theirs.entries()) {
    assert.deepEqual(ours[index].subarray(0, image.length), image, `settings ${index}`);
    assert.ok(ours[index].subarray(image.length).every((byte) => byte === 0xff), `padding of settings ${index}`);
    assert.equal(ours[index].length, PARTITION_BYTES);
  }
});

test("images from make_settings.py read back", () => {
  const images = pythonImages(AWKWARD);
  for (const [index, image] of images.entries()) {
    const result = readPartition(image);
    assert.equal(result.state, "valid", `settings ${index}: ${result.problem}`);
    assert.deepEqual(result.settings, AWKWARD[index]);
  }
});

test("bad settings are refused before an image is made", () => {
  assert.throws(() => buildPartition({ hostname: "Bad_Name" }), /hostname must be 1 to 32 lower-case/);
  assert.throws(() => buildPartition({ static_ip: "192.168.1.50" }), /gateway is needed with a static IP/);
  assert.throws(() => buildPartition({ tls_certificate: CERTIFICATE }), /tls_private_key must be given/);
  assert.deepEqual(Object.keys(findProblems({ ...ORDINARY, hostname: "x_", gateway: "1.2.3" })), ["hostname", "gateway"]);
});

// ---------------------------------------------------------------------------
//   Reading what is on a board
// ---------------------------------------------------------------------------

test("blank, foreign and damaged partitions are told apart", () => {
  const payload = new TextEncoder().encode('{"hostname":"a"}');
  const cases = [
    [blankPartition(), "blank"],
    [new Uint8Array(PARTITION_BYTES), "invalid"], // zeros
    [rawImage(payload, { magic: "VSEX" }), "invalid"],
    [rawImage(payload, { version: 2 }), "invalid"],
    [rawImage(payload, { flags: 1 }), "invalid"],
    [rawImage(payload, { crc: 1 }), "invalid"],
    [rawImage(payload, { length: 0 }), "invalid"],
    [rawImage(payload, { length: 40000 }), "invalid"],
    [rawImage(new TextEncoder().encode("[1,2]")), "invalid"],
    [rawImage(new TextEncoder().encode("{")), "invalid"],
    [rawImage(payload), "valid"],
  ];
  for (const [index, [image, state]] of cases.entries()) {
    assert.equal(readPartition(image).state, state, `case ${index}: ${readPartition(image).problem}`);
  }
});

// ---------------------------------------------------------------------------
//   Against the firmware's own parser
// ---------------------------------------------------------------------------

test("the flasher accepts exactly what the firmware accepts", { skip: !settingsTool && "set VACUULA_HOST_BUILD" }, () => {
  assert.ok(existsSync(settingsTool), `${settingsTool} not built (cmake --build <host build> --target tool_settings)`);
  const generated = generatedSettings(3000, 20261123);
  const images = generated.map(jsonImage);
  // Images the generator can't make with JSON.stringify: odd bytes and structure
  const odd = [
    rawImage(new Uint8Array([0x7b, 0x22, 0x68, 0x6f, 0x73, 0x74, 0x6e, 0x61, 0x6d, 0x65, 0x22, 0x3a, 0x22, 0xff, 0x22, 0x7d])), // {"hostname":"\xff"}
    rawImage(new TextEncoder().encode('{"wifi_ssid":"\\u00e9"}')),
    rawImage(new TextEncoder().encode('{"wifi_ssid":1}')),
    rawImage(new TextEncoder().encode('{"unknown":"x","hostname":"ok"}')),
    rawImage(new TextEncoder().encode(' {"hostname":"ok"} ')),
    rawImage(new TextEncoder().encode('{"hostname":"ok"}x')),
    rawImage(new TextEncoder().encode("null")),
  ];
  const verdicts = firmwareVerdicts([...images, ...odd]);

  const disagreements = [];
  for (const [index, image] of [...images, ...odd].entries()) {
    const ours = readPartition(image);
    const firmware = verdicts[index];
    const firmwareState = firmware.split(" ")[0];
    if (ours.state !== firmwareState) {
      disagreements.push(`#${index} ${JSON.stringify(generated[index] ?? "odd")}: flasher ${ours.state} (${ours.problem}), firmware ${firmware}`);
    } else if (ours.state === "invalid" && ours.problem !== firmware.slice(8) && [ours.problem, firmware.slice(8)].every((why) => /^\w+ (must|is) /.test(why))) {
      // Same verdict; when both blame one value, the wording should match too
      disagreements.push(`#${index} wording: flasher "${ours.problem}", firmware "${firmware.slice(8)}"`);
    }
  }
  const valid = verdicts.filter((verdict) => verdict === "valid").length;
  assert.ok(valid > 50 && valid < verdicts.length - 50, `want a mix of valid and invalid, got ${valid} valid`);
  assert.deepEqual(disagreements.slice(0, 10), []);
});

// ---------------------------------------------------------------------------
//   Partition tables (made by ESP-IDF's gen_esp32part.py)
// ---------------------------------------------------------------------------

const table = (name) => parseTable(new Uint8Array(readFileSync(join(here, name))));

test("partition tables are read like ESP-IDF writes them", () => {
  const current = table("partitions-0.4-16MB.bin");
  assert.deepEqual(
    current.map((partition) => [partition.label, hex(partition.offset), hex(partition.size)]),
    [
      ["nvs", "0x9000", "0x5000"],
      ["otadata", "0xE000", "0x2000"],
      ["app0", "0x10000", "0x300000"],
      ["app1", "0x310000", "0x2F0000"],
      ["settings", "0x600000", "0x10000"],
      ["spiffs", "0x610000", "0x9E0000"],
      ["coredump", "0xFF0000", "0x10000"],
    ],
  );
  assert.equal(settingsPartition(table("partitions-0.4-8MB.bin")).offset, 0x500000);
  assert.equal(settingsPartition(table("partitions-0.3-16MB.bin")), null);
  assert.equal(storagePartition(current).offset, 0x610000);
  assert.equal(parseTable(new Uint8Array(0xc00).fill(0xff)), null);
});

test("an update is offered only when nothing would be lost", () => {
  const new16 = table("partitions-0.4-16MB.bin");
  assert.deepEqual(updatePlan(new16, new16), { possible: true, needsSettings: false, reason: "" });
  assert.deepEqual(updatePlan(table("partitions-0.3-16MB.bin"), new16), { possible: true, needsSettings: true, reason: "" });
  assert.equal(updatePlan(table("partitions-0.4-8MB.bin"), new16).possible, false);
  assert.equal(updatePlan(null, new16).possible, false);
  // A settings area that moved
  const moved = new16.map((partition) => (partition.label === "settings" ? { ...partition, offset: 0x5f0000 } : partition));
  assert.equal(updatePlan(moved, new16).possible, false);
});
