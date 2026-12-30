/*
 * Vacuula ESP32, per-installation settings
 *
 * Copy this file to include/secrets.h and fill it in. secrets.h is
 * git-ignored; never commit it, it holds your Wi-Fi password.
 *
 * Everything here can also live in the board's settings partition instead
 * (written by the web flasher or tools/make_settings.py), which wins over
 * these values. Release builds ignore this file entirely.
 */
#pragma once

/* ---- Wi-Fi (2.4 GHz only, the ESP32-S3 has no 5 GHz radio) ---- */
#define WIFI_SSID     "your-ssid"
#define WIFI_PASSWORD "your-password"

/* ---- Optional: fixed IP. The robots connect to a fixed address, so either
   set this or give the board a DHCP reservation on your router. ---- */
// #define STATIC_IP      192, 168, 1, 50
// #define STATIC_GATEWAY 192, 168, 1, 1
// #define STATIC_SUBNET  255, 255, 255, 0
// #define STATIC_DNS     192, 168, 1, 1

/* ---- Timezone ----
   The robot needs the IANA name; the ESP32's own clock needs the POSIX
   rule. POSIX strings for most zones:
   https://github.com/nayarsystems/posix_tz_db/blob/master/zones.csv */
#define VACUULA_TZ_IANA  "America/Los_Angeles"
#define VACUULA_TZ_POSIX "PST8PDT,M3.2.0,M11.1.0"

/* ---- Optional: over-the-air updates ----
   Only used by a build with VACUULA_OTA=1; by default updates over Wi-Fi
   aren't built in at all (include/config.h). Even then they stay off
   until you set a password here. Without one, anyone on your network
   could flash their own firmware. */
// #define OTA_PASSWORD "change-me"

/* ---- Optional overrides (defaults live in include/config.h) ---- */
// #define VACUULA_HOSTNAME "vacuula-esp"   // -> http://vacuula-esp.local
// #define WEB_PORT 80
// #define GEN4_PORT 3443
// #define VACUULA_EXTRA_HOSTS "vacuum.example.com"  // if you use your own DNS name
// #define STATUS_LIGHTS 0              // keep the board's LEDs dark
// #define STATUS_LED_BRIGHTNESS 10     // RGB LED brightness, 0..255 (default 20)
