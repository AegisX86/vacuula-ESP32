# Flasher tests

```
node --test "tests/flasher/*.test.mjs"
```

from the repository folder. Some tests need more, and are skipped (saying why) without it:

| Needs                                         | For                                                              |
| --------------------------------------------- | ---------------------------------------------------------------- |
| `VACUULA_HOST_BUILD=build-host` (see host/)   | the firmware's own settings parser, and mbedTLS loading certificates |
| `flasher/vendor/x509.js` (`npm run vendor`)   | certificate tests and the page flows                             |
| Python 3 with `cryptography`                  | certificate checks, and `tools/make_settings.py`                 |
| Playwright with Chromium                      | the page flows, against a pretend board                          |

`partitions-*.bin` are partition tables made by ESP-IDF's own `gen_esp32part.py` from `partitions/*.csv`
(`partitions-0.3-16MB.bin` from the layout before 0.4.0).
