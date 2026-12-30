/*
 * Vacuula ESP32 flasher, talking to the board
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * A thin layer over esptool-js (Espressif, Apache-2.0), which speaks the
 * ESP32's ROM bootloader protocol over Web Serial. This file adds only
 * what the flasher needs on top: reading the partition table and
 * settings, restarting into the new firmware, and listening to the boot
 * log afterwards so the page can say whether Wi-Fi came up.
 *
 * Two kinds of USB port exist on these boards. The ESP32-S3's own USB
 * ("USB" on a DevKitC) disappears from the computer for a moment every
 * time the chip restarts, so after a restart the port is looked for
 * again. A USB-to-serial chip ("COM" or "UART") stays connected.
 */
import { ESPLoader, Transport } from "../vendor/esptool.js";
import { TABLE_BYTES, TABLE_OFFSET, parseTable, settingsPartition } from "./partitions.js";

// Ignored by the ESP32-S3's own USB; speeds up USB-to-serial chips.
const FLASH_BAUD_RATE = 921600;
// What the firmware prints its log at (monitor_speed in platformio.ini)
const LOG_BAUD_RATE = 115200;

const sleep = (milliseconds) => new Promise((resolve) => setTimeout(resolve, milliseconds));

export function webSerialAvailable() {
  return "serial" in navigator;
}

export class Board {
  /**
   * Ask the user to pick the board's port (the browser shows a list),
   * then connect to its bootloader. log(line) receives esptool's messages.
   */
  static async choose(log) {
    const port = await navigator.serial.requestPort();
    const board = new Board(port, log);
    await board.connect();
    return board;
  }

  constructor(port, log) {
    this.port = port;
    this.log = log;
    this.transport = null;
    this.loader = null;
    this.listening = null;
  }

  // -------------------------------------------------------------------------
  //   Bootloader connection
  // -------------------------------------------------------------------------

  async connect() {
    const terminal = {
      clean() {},
      writeLine: (line) => this.log(line),
      write: (text) => this.log(text),
    };
    this.transport = new Transport(this.port, false);
    this.loader = new ESPLoader({ transport: this.transport, baudrate: FLASH_BAUD_RATE, terminal, debugLogging: false });
    try {
      this.description = await this.loader.main("default_reset");
    } catch (error) {
      await this.close();
      throw new Error(
        "The board didn't answer. Hold BOOT, tap RST, let go of BOOT, then connect again. " + `(${error.message ?? error})`,
      );
    }
    this.chipName = this.loader.chip.CHIP_NAME;
    this.flashSize = (await this.loader.detectFlashSize()) ?? "unknown";
    this.psramMegabytes = await this.readPsramSize();
  }

  /**
   * How much PSRAM the chip says it has built in, in MB: 0 for none, null
   * when it can't be read. Espressif writes this into the chip (eFuses) at
   * the factory; the codes are those in esptool's esp32s3 get_psram_cap().
   */
  async readPsramSize() {
    const megabytesByCode = { 0: 0, 1: 8, 2: 2, 3: 16 };
    try {
      return megabytesByCode[await this.loader.chip.getPsramCap(this.loader)] ?? null;
    } catch {
      return null; // not an ESP32-S3, or the read failed; not worth stopping for
    }
  }

  /** Close the port, for example before connecting again. Never throws. */
  async close() {
    try {
      await this.transport?.disconnect();
    } catch {
      // Already gone (unplugged, or restarted on its own USB)
    }
    this.transport = null;
    this.loader = null;
  }

  // -------------------------------------------------------------------------
  //   Reading
  // -------------------------------------------------------------------------

  async read(offset, size, onProgress) {
    return this.loader.readFlash(offset, size, (packet, done, total) => onProgress?.(done / total));
  }

  /**
   * What is on the board now: { partitions, settingsImage }. Either is
   * null when it isn't there (blank flash, or firmware before 0.4.0).
   */
  async readInstalled() {
    const partitions = parseTable(await this.read(TABLE_OFFSET, TABLE_BYTES));
    const settings = settingsPartition(partitions);
    const settingsImage = settings ? await this.read(settings.offset, settings.size) : null;
    return { partitions, settingsImage };
  }

  // -------------------------------------------------------------------------
  //   Writing and erasing
  // -------------------------------------------------------------------------

  /**
   * Write [{ offset, data }]. esptool-js compresses the data, and checks
   * each part afterwards by MD5 against what is now in the flash.
   * onProgress(fraction) covers all the parts together.
   */
  async write(parts, { eraseAll = false, onProgress } = {}) {
    const total = parts.reduce((sum, part) => sum + part.data.length, 0);
    const before = parts.map((_, index) => parts.slice(0, index).reduce((sum, part) => sum + part.data.length, 0));
    await this.loader.writeFlash({
      fileArray: parts.map((part) => ({ data: part.data, address: part.offset })),
      flashMode: "keep",
      flashFreq: "keep",
      flashSize: "keep", // the bootloader from the build already has these right
      eraseAll,
      compress: true,
      reportProgress: (index, written, size) => onProgress?.((before[index] + (written / size) * parts[index].data.length) / total),
    });
  }

  async eraseEverything() {
    await this.loader.eraseFlash();
  }

  // -------------------------------------------------------------------------
  //   Restarting and the boot log
  // -------------------------------------------------------------------------

  /**
   * Restart into the firmware and hand each line the board prints to
   * onLine, until stopListening() is called. Resolves to false if the
   * port could not be found again (then the user can press RST and pick
   * the port once more).
   */
  async restartAndListen(onLine) {
    const previousPort = this.port;
    const usbInfo = previousPort.getInfo();
    // esptool's hard reset: chip held in reset (RTS) with BOOT released (DTR off)
    await this.transport.setDTR(false);
    await this.transport.setRTS(true);
    await sleep(100);
    await this.transport.setRTS(false);
    await this.close();

    this.listening = { stopped: false, reader: null };
    // The board's own USB can drop out more than once while it starts
    for (let attempt = 0; attempt < 4 && !this.listening.stopped; attempt++) {
      const port = await findPortAgain(previousPort, usbInfo);
      if (!port) return false;
      this.port = port;
      const ended = await this.readLines(port, onLine);
      if (ended === "stopped") return true;
    }
    return this.listening.stopped;
  }

  /** Listen to a port the user picked again (after pressing RST). */
  async listenTo(port, onLine) {
    this.port = port;
    this.listening = { stopped: false, reader: null };
    await port.open({ baudRate: LOG_BAUD_RATE });
    await port.setSignals({ dataTerminalReady: false, requestToSend: false });
    await this.readLines(port, onLine);
  }

  /** Read lines until stopped ("stopped") or the port goes away ("lost"). */
  async readLines(port, onLine) {
    const decoder = new TextDecoder();
    let pending = "";
    const reader = port.readable.getReader();
    this.listening.reader = reader;
    try {
      while (!this.listening.stopped) {
        const { value, done } = await reader.read();
        if (done) break;
        pending += decoder.decode(value, { stream: true });
        const lines = pending.split(/\r?\n/);
        pending = lines.pop();
        // Colour codes from the log are dropped; the page colours lines itself
        for (const line of lines) onLine(line.replace(/\x1b\[[0-9;]*m/g, ""));
      }
    } catch {
      // The board restarted on its own USB, or was unplugged
    } finally {
      reader.releaseLock();
      try {
        await port.close();
      } catch {
        // Already closed
      }
    }
    return this.listening.stopped ? "stopped" : "lost";
  }

  async stopListening() {
    if (!this.listening) return;
    this.listening.stopped = true;
    try {
      await this.listening.reader?.cancel();
    } catch {
      // Nothing to cancel
    }
  }
}

/**
 * The board's port after a restart, opened for its log, or null after a
 * few seconds. A USB-to-serial chip keeps its port object; the ESP32's
 * own USB comes back as a new one with the same USB IDs, which the
 * browser lets this page open again without asking.
 */
async function findPortAgain(previousPort, usbInfo, timeoutMilliseconds = 10000) {
  const deadline = Date.now() + timeoutMilliseconds;
  await sleep(300);
  while (Date.now() < deadline) {
    const ports = await navigator.serial.getPorts();
    const sameIds = (port) =>
      port.getInfo().usbVendorId === usbInfo.usbVendorId && port.getInfo().usbProductId === usbInfo.usbProductId;
    const port = ports.find((candidate) => candidate === previousPort) ?? ports.find(sameIds);
    if (port) {
      try {
        await port.open({ baudRate: LOG_BAUD_RATE });
        // Both lines off: neither the reset nor the BOOT pin is touched
        await port.setSignals({ dataTerminalReady: false, requestToSend: false });
        return port;
      } catch {
        // Still restarting, or already open from an earlier attempt
      }
    }
    await sleep(300);
  }
  return null;
}
