/*
 * Flasher tests: a pretend board behind a pretend navigator.serial
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Loaded into the page before its own scripts (Playwright addInitScript).
 * fake-esptool.js stands in for esptool-js and works on the same board.
 *
 * window.fakeBoard is the board:
 *   flash            16 MB of flash, erased (0xFF) to start with
 *   flashSize        what the flash chip reports
 *   psramCode        the chip's eFuse code for its PSRAM: 0 none, 1 8 MB,
 *                    2 2 MB; null makes the read fail
 *   bootLines        what the firmware prints after a restart
 *   ownUsb           true: like the ESP32-S3's own USB, the port goes away
 *                    on a restart and comes back as a new port object
 *   unresponsive     true: the bootloader never answers
 *   ignoresReset     true: like a brand-new board after its first flash,
 *                    the reset from the page does nothing; pressReset()
 *                    is the RST button
 *   writes, erases, restarts   what happened, for the tests to check
 */
(() => {
  const board = {
    flash: new Uint8Array(16 * 1024 * 1024).fill(0xff),
    flashSize: "16MB",
    psramCode: 1,
    bootLines: [],
    ownUsb: true,
    unresponsive: false,
    ignoresReset: false,
    writes: [],
    erases: 0,
    restarts: 0,
    ports: [],
  };
  window.fakeBoard = board;

  const encoder = new TextEncoder();

  class FakePort {
    constructor() {
      this.isOpen = false;
      this.readable = null;
      this.writable = null;
      this.signals = {};
      this.gone = false;
    }

    getInfo() {
      return { usbVendorId: 0x303a, usbProductId: 0x1001 };
    }

    async open() {
      if (this.gone) throw new DOMException("The device has been lost.", "NetworkError");
      if (this.isOpen) throw new DOMException("The port is already open.", "InvalidStateError");
      this.isOpen = true;
      // After a restart the firmware's log comes out of the port
      const lines = board.restarts > 0 ? [...board.bootLines] : [];
      const port = this;
      this.readable = new ReadableStream({
        start(controller) {
          port.controller = controller;
          lines.forEach((line, index) =>
            setTimeout(() => {
              try {
                controller.enqueue(encoder.encode(line + "\r\n"));
              } catch {
                // Reader went away
              }
            }, 30 * (index + 1)),
          );
        },
      });
      this.writable = new WritableStream();
    }

    async close() {
      if (this.readable?.locked) throw new DOMException("The port is locked.", "InvalidStateError");
      this.isOpen = false;
      this.readable = this.writable = null;
    }

    async setSignals(signals) {
      Object.assign(this.signals, signals);
    }
  }

  /** Called by the fake esptool on a hard reset. */
  board.restart = () => {
    board.restarts++;
    if (!board.ownUsb) return;
    // The ESP32-S3's own USB drops off the bus and comes back as a new device
    const old = board.ports.splice(0);
    for (const port of old) {
      port.gone = true;
      // A reader on the old port sees the device go away, as in Chrome
      try {
        port.controller?.error(new DOMException("The device has been lost.", "NetworkError"));
      } catch {
        // Already closed
      }
    }
    setTimeout(() => board.ports.push(new FakePort()), 400);
  };

  board.pressReset = board.restart;

  board.ports.push(new FakePort());
  const serial = {
    async requestPort() {
      if (!board.ports.length) throw new DOMException("No port selected by the user.", "NotFoundError");
      return board.ports[0];
    },
    async getPorts() {
      return [...board.ports];
    },
    addEventListener() {},
    removeEventListener() {},
  };
  Object.defineProperty(navigator, "serial", { value: serial, configurable: true });
})();
