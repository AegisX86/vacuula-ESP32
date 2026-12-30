/*
 * Vacuula ESP32 flasher, settings image
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Port of Vacuula (github.com/vacuula/vacuula) by Philip and Jairo, AGPL-3.0
 *
 * Builds and reads the image the firmware keeps in its "settings"
 * partition. Three places know this format and must agree:
 *
 *   src/core/settings.cpp   the firmware, which has the final say
 *   tools/make_settings.py  the command-line version
 *   this file               the browser version
 *
 * The checks below are copied from check_value() in settings.cpp, with
 * the same wording, so a value the form accepts is a value the board
 * accepts. The firmware rejects the whole image if one value is wrong.
 *
 * Image layout (all numbers little-endian):
 *
 *   0   "VSET"
 *   4   format version, 1
 *   5   flags, 0
 *   6   reserved, 0 (two bytes)
 *   8   payload length in bytes
 *   12  CRC-32 (zlib) of the payload
 *   16  payload: a JSON object of strings
 *
 * No browser APIs beyond TextEncoder and TextDecoder, so the tests run
 * this file in Node as it is.
 */

// ---------------------------------------------------------------------------
//   Format
// ---------------------------------------------------------------------------

export const PARTITION_BYTES = 64 * 1024;
const MAGIC = "VSET";
const FORMAT_VERSION = 1;
const HEADER_BYTES = 16;
const MAX_PAYLOAD_BYTES = 32 * 1024; // the firmware's limit
const MAX_PEM_BYTES = 8 * 1024;

// The keys the firmware knows, in the order they are written.
export const SETTING_KEYS = [
  "wifi_ssid",
  "wifi_password",
  "hostname",
  "static_ip",
  "gateway",
  "subnet",
  "dns",
  "extra_hosts",
  "timezone",
  "timezone_posix",
  "ota_password",
  "tls_certificate",
  "tls_private_key",
];

// What a board without settings uses (include/config.h).
export const DEFAULT_SETTINGS = {
  hostname: "vacuula-esp",
  timezone: "Etc/UTC",
  timezone_posix: "UTC0",
};

const encoder = new TextEncoder();
const decoder = new TextDecoder("utf-8", { fatal: true });

/** Length in UTF-8 bytes, which is what the firmware counts. */
function byteLength(text) {
  return encoder.encode(text).length;
}

/** CRC-32 as zlib computes it (the firmware's settings_crc32). */
export function crc32(bytes) {
  let crc = 0xffffffff;
  for (const byte of bytes) {
    crc ^= byte;
    for (let bit = 0; bit < 8; bit++) {
      crc = (crc >>> 1) ^ (0xedb88320 & -(crc & 1));
    }
  }
  return (crc ^ 0xffffffff) >>> 0;
}

// ---------------------------------------------------------------------------
//   Checks, one per kind of value (check_value in settings.cpp)
// ---------------------------------------------------------------------------

const LOWER_DIGITS_DASH = /^[a-z0-9-]*$/;
const PRINTABLE_ASCII = /^[\x20-\x7e]*$/;

function isIPv4(text) {
  const parts = text.split(".");
  if (parts.length !== 4) return false;
  // Plain decimal only: no "010", which some tools read as octal
  return parts.every((part) => /^(0|[1-9][0-9]{0,2})$/.test(part) && Number(part) <= 255);
}

/**
 * Why a value would be rejected, or "" if it is fine. The wording is the
 * firmware's, so the form and the board's /esp page say the same thing.
 */
export function checkValue(key, value) {
  const bytes = byteLength(value);
  switch (key) {
    case "wifi_ssid":
      // Any bytes but NUL: network names may be UTF-8
      if (bytes < 1 || bytes > 32 || value.includes("\0")) return "must be 1 to 32 bytes";
      break;
    case "wifi_password": {
      const hexKey = value.length === 64 && /^[0-9a-fA-F]+$/.test(value);
      if (value !== "" && !hexKey && (bytes < 8 || bytes > 63 || /[\x00-\x1f]/.test(value))) {
        return "must be empty (open network), 8 to 63 characters, or 64 hex digits";
      }
      break;
    }
    case "hostname":
      if (bytes < 1 || bytes > 32 || !LOWER_DIGITS_DASH.test(value) || value.startsWith("-") || value.endsWith("-")) {
        return "must be 1 to 32 lower-case letters, digits and dashes, not starting or ending with a dash";
      }
      break;
    case "static_ip":
    case "gateway":
    case "subnet":
    case "dns":
      if (value !== "" && !isIPv4(value)) return "must be an IPv4 address like 192.168.1.50, or empty";
      break;
    case "extra_hosts":
      if (bytes > 255 || !/^[a-z0-9., -]*$/.test(value)) {
        return "must be lower-case host names separated by commas, 255 characters at most";
      }
      break;
    case "timezone":
      if (bytes < 1 || bytes > 64 || !/^[A-Za-z0-9/_+-]+$/.test(value)) {
        return "must be an IANA name like America/Los_Angeles";
      }
      break;
    case "timezone_posix":
      if (bytes < 1 || bytes > 64 || !PRINTABLE_ASCII.test(value) || value.includes(" ")) {
        return "must be a POSIX TZ rule like PST8PDT,M3.2.0,M11.1.0";
      }
      break;
    case "ota_password":
      if (value !== "" && (bytes < 8 || bytes > 64 || !PRINTABLE_ASCII.test(value))) {
        return "must be empty (updates over Wi-Fi off) or 8 to 64 characters";
      }
      break;
    case "tls_certificate":
    case "tls_private_key": {
      if (bytes > MAX_PEM_BYTES) return "is too long";
      if (!/^[\x20-\x7e\r\n]*$/.test(value)) return "is not PEM text";
      if (key === "tls_certificate" && !value.includes("-----BEGIN CERTIFICATE-----")) {
        return "is not a PEM certificate";
      }
      if (key === "tls_private_key" && !value.includes("PRIVATE KEY-----")) return "is not a PEM private key";
      if (key === "tls_private_key" && value.includes("ENCRYPTED")) {
        return "is password protected; the board needs an unencrypted key";
      }
      break;
    }
    default:
      return "is not a setting this firmware knows";
  }
  return "";
}

/**
 * Every problem with a set of settings, as { key: why }. Empty when the
 * board will accept them. The last two checks involve two values, so they
 * are reported against the value that is missing.
 */
export function findProblems(settings) {
  const problems = {};
  for (const [key, value] of Object.entries(settings)) {
    if (typeof value !== "string") {
      problems[key] = "must be text";
      continue;
    }
    const why = checkValue(key, value);
    if (why) problems[key] = why;
  }
  // Values the board would fall back to if they were left out
  const merged = { ...DEFAULT_SETTINGS, ...settings };
  if (merged.static_ip) {
    if (!merged.gateway) problems.gateway ??= "is needed with a static IP";
    if (!merged.subnet) problems.subnet ??= "is needed with a static IP";
  }
  const hasCertificate = "tls_certificate" in settings;
  const hasKey = "tls_private_key" in settings;
  if (hasCertificate && !hasKey) problems.tls_private_key ??= "must be given with the certificate";
  if (hasKey && !hasCertificate) problems.tls_certificate ??= "must be given with the private key";
  return problems;
}

// ---------------------------------------------------------------------------
//   Writing and reading the image
// ---------------------------------------------------------------------------

/**
 * The whole partition (64 KB) for a { key: string } object. The space
 * after the settings is 0xFF, as erased flash is, so nothing from older,
 * longer settings (an old private key, say) is left behind.
 * Throws if the board would reject the settings.
 */
export function buildPartition(settings) {
  const problems = findProblems(settings);
  const keys = Object.keys(problems);
  if (keys.length) throw new Error(`${keys[0]} ${problems[keys[0]]}`);

  // Known keys in a fixed order, so the same settings give the same image
  const ordered = {};
  for (const key of SETTING_KEYS) {
    if (key in settings) ordered[key] = settings[key];
  }
  const payload = encoder.encode(JSON.stringify(ordered));
  if (payload.length > MAX_PAYLOAD_BYTES) throw new Error("the settings are too large for the board");

  const partition = new Uint8Array(PARTITION_BYTES).fill(0xff);
  const header = new DataView(partition.buffer, 0, HEADER_BYTES);
  partition.set(encoder.encode(MAGIC), 0);
  header.setUint8(4, FORMAT_VERSION);
  header.setUint8(5, 0); // flags
  header.setUint16(6, 0, true); // reserved
  header.setUint32(8, payload.length, true);
  header.setUint32(12, crc32(payload), true);
  partition.set(payload, HEADER_BYTES);
  return partition;
}

/** A partition of erased flash: the board then has no settings. */
export function blankPartition() {
  return new Uint8Array(PARTITION_BYTES).fill(0xff);
}

/**
 * What a settings partition holds, as one of:
 *   { state: "blank" }
 *   { state: "valid", settings }
 *   { state: "invalid", problem }   the board would ignore it, and why
 */
export function readPartition(image) {
  if (image.length < HEADER_BYTES) return { state: "invalid", problem: "the settings partition is too small" };
  const header = image.subarray(0, HEADER_BYTES);
  const magic = encoder.encode(MAGIC);
  if (!magic.every((byte, index) => header[index] === byte)) {
    if (header.every((byte) => byte === 0xff)) return { state: "blank" };
    return { state: "invalid", problem: "the settings partition holds something that isn't settings" };
  }
  const view = new DataView(image.buffer, image.byteOffset, HEADER_BYTES);
  if (view.getUint8(4) !== FORMAT_VERSION) {
    return { state: "invalid", problem: `settings format ${view.getUint8(4)} is newer than this flasher understands` };
  }
  if (view.getUint8(5) !== 0 || view.getUint16(6, true) !== 0) {
    return { state: "invalid", problem: "the settings use options this flasher doesn't support" };
  }
  const length = view.getUint32(8, true);
  if (length === 0 || length > MAX_PAYLOAD_BYTES || length > image.length - HEADER_BYTES) {
    return { state: "invalid", problem: "the settings length is impossible" };
  }
  const payload = image.subarray(HEADER_BYTES, HEADER_BYTES + length);
  if (crc32(payload) !== view.getUint32(12, true)) {
    return { state: "invalid", problem: "the settings are damaged (checksum mismatch)" };
  }

  // Two differences from the firmware, both only possible in a hand-made
  // image (this flasher and make_settings.py write neither):
  //   - the board takes any bytes in a network name; text here must be
  //     UTF-8, or the form couldn't show and write it back unchanged
  //   - JSON.parse keeps the last of two equal keys; the board rejects them
  let text;
  try {
    text = decoder.decode(payload);
  } catch {
    return { state: "invalid", problem: "the settings have text that isn't UTF-8, which this flasher can't edit" };
  }
  let parsed;
  try {
    parsed = JSON.parse(text);
  } catch {
    return { state: "invalid", problem: "the settings are not valid JSON" };
  }
  if (parsed === null || typeof parsed !== "object" || Array.isArray(parsed)) {
    return { state: "invalid", problem: "the settings are not a JSON object" };
  }
  // Keys the firmware doesn't know are skipped there too
  const settings = {};
  for (const key of SETTING_KEYS) {
    if (key in parsed) settings[key] = parsed[key];
  }
  const problems = findProblems(settings);
  const first = Object.keys(problems)[0];
  if (first) return { state: "invalid", problem: `${first} ${problems[first]}` };
  return { state: "valid", settings };
}
