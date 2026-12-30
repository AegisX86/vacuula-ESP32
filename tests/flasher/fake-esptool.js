/*
 * Flasher tests: a pretend esptool-js
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Served in place of vendor/esptool.js. Has the parts of the esptool-js
 * 0.7.1 API the flasher uses, with the same names and arguments, working
 * on window.fakeBoard (fake-serial.js). It is strict where the real one
 * would fail or misbehave, so a wrong call shows up as a test failure:
 * options it doesn't expect, unaligned writes, reads past the flash.
 */
const SECTOR = 4096;

function board() {
  return window.fakeBoard;
}

export class Transport {
  constructor(device, tracing = false) {
    this.device = device;
    this.tracing = tracing;
    this.dtr = false;
    this.rts = false;
  }

  async setDTR(state) {
    this.dtr = state;
    await this.device.setSignals({ dataTerminalReady: state });
  }

  async setRTS(state) {
    const releasing = this.rts && !state;
    this.rts = state;
    await this.device.setSignals({ requestToSend: state });
    // RTS low again with DTR off: the chip comes out of reset into its firmware
    if (releasing && !this.dtr && !board().ignoresReset) board().restart();
  }

  async disconnect() {
    if (this.device.isOpen) await this.device.close();
  }
}

export class ESPLoader {
  constructor(options) {
    const expected = ["transport", "baudrate", "terminal", "debugLogging"];
    for (const key of Object.keys(options)) {
      if (!expected.includes(key)) throw new Error(`fake esptool: unexpected option ${key}`);
    }
    this.transport = options.transport;
    this.terminal = options.terminal;
    this.chip = null;
  }

  async main(mode = "default_reset") {
    if (mode !== "default_reset") throw new Error(`fake esptool: unexpected mode ${mode}`);
    await this.transport.device.open({ baudRate: 115200 });
    if (board().unresponsive) {
      throw new Error("Failed to connect with the device");
    }
    this.chip = {
      CHIP_NAME: "ESP32-S3",
      // Like the real one, it reads the chip through the loader it is given
      getPsramCap: async (loader) => {
        if (loader !== this) throw new Error("fake esptool: getPsramCap needs the loader");
        if (board().psramCode === null) throw new Error("fake esptool: read failed");
        return board().psramCode;
      },
    };
    this.terminal.writeLine("Chip is ESP32-S3 (QFN56) (revision v0.2)");
    return "ESP32-S3 (QFN56) (revision v0.2)";
  }

  async detectFlashSize() {
    return board().flashSize;
  }

  async readFlash(address, size, onPacketReceived = null) {
    const flash = board().flash;
    if (address < 0 || address + size > flash.length) throw new Error("fake esptool: read past the end of flash");
    onPacketReceived?.(new Uint8Array(0), size, size);
    return flash.slice(address, address + size);
  }

  async writeFlash(options) {
    const flash = board().flash;
    for (const [key, value] of Object.entries({ flashMode: "keep", flashFreq: "keep", flashSize: "keep", compress: true })) {
      if (options[key] !== value) throw new Error(`fake esptool: ${key} should be ${value}, is ${options[key]}`);
    }
    if (typeof options.eraseAll !== "boolean") throw new Error("fake esptool: eraseAll should be a boolean");
    if (options.eraseAll) {
      flash.fill(0xff);
      board().erases++;
    }
    for (const [index, file] of options.fileArray.entries()) {
      if (!(file.data instanceof Uint8Array)) throw new Error("fake esptool: data should be a Uint8Array");
      if (file.address % SECTOR) throw new Error(`fake esptool: ${file.address} is not sector aligned`);
      if (file.address + file.data.length > flash.length) throw new Error("fake esptool: write past the end of flash");
      // Like the real chip: whole sectors are erased, then written
      const end = Math.ceil((file.address + file.data.length) / SECTOR) * SECTOR;
      flash.fill(0xff, file.address, end);
      flash.set(file.data, file.address);
      board().writes.push({ address: file.address, length: file.data.length });
      options.reportProgress?.(index, file.data.length / 2, file.data.length);
      options.reportProgress?.(index, file.data.length, file.data.length);
    }
  }

  async eraseFlash() {
    board().flash.fill(0xff);
    board().erases++;
  }
}
