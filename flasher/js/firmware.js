/*
 * Vacuula ESP32 flasher, firmware package
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * The firmware files sit next to this page, in firmware/, with a
 * manifest written by tools/package_release.py:
 *
 *   {
 *     "name": "Vacuula ESP32",
 *     "version": "0.4.1",
 *     "builds": [{
 *       "board": "esp32s3_n16r8",
 *       "description": "ESP32-S3 DevKitC N16R8 ...",
 *       "chip": "ESP32-S3",
 *       "flash_size": "16MB",
 *       "psram_mb": 8,
 *       "files": [{ "role": "bootloader", "path": "...", "offset": 0, "size": 20208, "sha256": "..." }, ...]
 *     }]
 *   }
 *
 * Roles: bootloader, partitions, boot_app0 (selects the first app slot)
 * and app. Every file is checked against its size and SHA-256 before
 * anything is written, so a half-downloaded or swapped file never reaches
 * the board.
 */

export const FIRMWARE_FOLDER = "firmware/";
const ROLES = ["bootloader", "partitions", "boot_app0", "app"];

/** The manifest, or an Error saying why it couldn't be loaded. */
export async function loadManifest() {
  const response = await fetch(FIRMWARE_FOLDER + "manifest.json", { cache: "no-cache" });
  if (!response.ok) {
    throw new Error(`no firmware package next to this page (firmware/manifest.json: ${response.status})`);
  }
  const manifest = await response.json();
  for (const build of manifest.builds ?? []) {
    const roles = build.files.map((file) => file.role).sort();
    if (roles.join() !== [...ROLES].sort().join()) {
      throw new Error(`firmware package for ${build.board} is incomplete (has ${roles.join(", ")})`);
    }
  }
  return manifest;
}

/**
 * The builds that fit a connected chip, e.g. ("ESP32-S3", "16MB"). PSRAM
 * is left to the page, which warns about it instead of ruling a board out
 * (see psramProblem in main.js).
 */
export function buildsFor(manifest, chipName, flashSize) {
  return manifest.builds.filter((build) => build.chip === chipName && build.flash_size === flashSize);
}

function toHex(buffer) {
  return [...new Uint8Array(buffer)].map((byte) => byte.toString(16).padStart(2, "0")).join("");
}

/**
 * The files of one build as { role: { offset, data } }, each checked.
 * Throws naming the file that doesn't match.
 */
export async function loadBuild(build) {
  const files = {};
  for (const file of build.files) {
    const response = await fetch(FIRMWARE_FOLDER + file.path, { cache: "no-cache" });
    if (!response.ok) throw new Error(`could not download ${file.path} (${response.status})`);
    const data = new Uint8Array(await response.arrayBuffer());
    const digest = toHex(await crypto.subtle.digest("SHA-256", data));
    if (data.length !== file.size || digest !== file.sha256) {
      throw new Error(`${file.path} is not the file the package lists (damaged or replaced), so nothing was written`);
    }
    files[file.role] = { offset: file.offset, data };
  }
  return files;
}
