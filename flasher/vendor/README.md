# vendor

Two libraries the flasher uses, made by `build-vendor.mjs` from the versions pinned in `../package.json`. They
are build output, so they are not in git; make them with:

```
cd flasher
npm install     # npm ci, once package-lock.json exists
npm run vendor
```

| File         | What                                                                                    | Licences                                         |
| ------------ | --------------------------------------------------------------------------------------- | ------------------------------------------------ |
| `esptool.js` | [esptool-js](https://github.com/espressif/esptool-js) 0.7.1 by Espressif, as published | Apache-2.0, with pako (MIT and Zlib) inside      |
| `x509.js`    | [@peculiar/x509](https://github.com/PeculiarVentures/x509) 3.1.0 and its dependencies   | MIT; asn1js BSD-3-Clause, reflect-metadata Apache-2.0, tslib 0BSD |

esptool-js talks to the ESP32's ROM bootloader over Web Serial: connect, read, write, erase. @peculiar/x509 makes
and reads the TLS certificate; the key itself comes from the browser's WebCrypto.

`licenses/` has the licence of every package inside either file, copied from each package by the build script.
