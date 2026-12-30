/*
 * Vacuula ESP32 flasher, partition tables
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * The partition table at 0x8000 says where everything on the board
 * lives. The flasher reads the board's table to see what is installed,
 * and compares it with the table in the firmware package to decide
 * whether an update can keep the maps and settings.
 *
 * Table format (ESP-IDF, components/partition_table/gen_esp32part.py):
 * 32-byte entries, little-endian, until an entry that doesn't start with
 * the magic. An MD5 entry (magic 0xEBEB) may follow the last partition.
 *
 *   0   magic 0x50AA (bytes AA 50)
 *   2   type      (0 app, 1 data)
 *   3   subtype
 *   4   offset
 *   8   size
 *   12  label, 16 bytes, NUL padded
 *   28  flags
 */

export const TABLE_OFFSET = 0x8000;
export const TABLE_BYTES = 0xc00;
const ENTRY_BYTES = 32;
const ENTRY_MAGIC = 0x50aa;

// The partitions this firmware cares about, by type and subtype
const DATA = 1;
const SETTINGS_SUBTYPE = 0x40; // our own, see partitions/*.csv
const LITTLEFS_SUBTYPE = 0x82; // "spiffs" in the CSV; LittleFS lives there

/**
 * The partitions in a table, as [{ label, type, subtype, offset, size }],
 * or null when the bytes are not a partition table (blank flash, say).
 */
export function parseTable(bytes) {
  const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const partitions = [];
  for (let start = 0; start + ENTRY_BYTES <= bytes.length; start += ENTRY_BYTES) {
    if (view.getUint16(start, true) !== ENTRY_MAGIC) break;
    const labelBytes = bytes.subarray(start + 12, start + 28);
    const labelEnd = labelBytes.indexOf(0);
    partitions.push({
      label: new TextDecoder().decode(labelEnd < 0 ? labelBytes : labelBytes.subarray(0, labelEnd)),
      type: view.getUint8(start + 2),
      subtype: view.getUint8(start + 3),
      offset: view.getUint32(start + 4, true),
      size: view.getUint32(start + 8, true),
    });
  }
  return partitions.length ? partitions : null;
}

function find(partitions, subtype) {
  return partitions?.find((partition) => partition.type === DATA && partition.subtype === subtype) ?? null;
}

/** The settings partition, or null (firmware before 0.4.0 has none). */
export function settingsPartition(partitions) {
  return find(partitions, SETTINGS_SUBTYPE);
}

/** The partition holding robots, maps and runs. */
export function storagePartition(partitions) {
  return find(partitions, LITTLEFS_SUBTYPE);
}

function samePlace(first, second) {
  return Boolean(first && second && first.offset === second.offset && first.size === second.size);
}

/**
 * Whether new firmware can be written over what the board has without
 * losing anything, and if not, why not. Two things must stay where they
 * are: the storage partition (robots, maps, runs) and, if the board has
 * one, the settings partition. Everything else (the app slots) may move.
 *
 * Returns { possible, needsSettings, reason }. needsSettings is true when
 * the board has no settings partition yet (0.3.x): the area becomes one,
 * and the release firmware has nothing compiled in to fall back on.
 */
export function updatePlan(boardPartitions, packagePartitions) {
  if (!boardPartitions) {
    return { possible: false, reason: "The board has no partition table (blank or erased). Use Install." };
  }
  const boardStorage = storagePartition(boardPartitions);
  const newStorage = storagePartition(packagePartitions);
  if (!samePlace(boardStorage, newStorage)) {
    return {
      possible: false,
      reason: "The storage area is in a different place in this firmware, so an update would lose the maps. Use Install.",
    };
  }
  const boardSettings = settingsPartition(boardPartitions);
  const newSettings = settingsPartition(packagePartitions);
  if (boardSettings && !samePlace(boardSettings, newSettings)) {
    return { possible: false, reason: "The settings area is in a different place in this firmware. Use Install." };
  }
  return { possible: true, needsSettings: !boardSettings, reason: "" };
}

/** "0x600000" for log lines and the page. */
export function hex(number) {
  return "0x" + number.toString(16).toUpperCase();
}
