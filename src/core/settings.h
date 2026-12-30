/*
 * Vacuula ESP32, per-installation settings
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * The Wi-Fi details, names, timezone, OTA password and TLS certificate of
 * one installation. They come from one of two places:
 *
 *   the settings partition   written by the web flasher (or
 *                            tools/make_settings.py), read at boot
 *   compiled in              include/secrets.h and certs/, for people who
 *                            build the firmware themselves
 *
 * The partition wins where it has a value; anything it leaves out falls
 * back to the compiled value. A release build has nothing compiled in.
 *
 * Partition layout (all numbers little-endian):
 *   0   4  magic "VSET"
 *   4   1  format version, 1
 *   5   1  flags, 0 (reserved for an encrypted payload later)
 *   6   2  reserved, 0
 *   8   4  payload length in bytes
 *   12  4  CRC-32 (IEEE, as zlib.crc32) of the payload
 *   16  .. payload: one JSON object, UTF-8, keys as in parse_settings()
 * Erased flash (0xFF) means "no settings". tools/make_settings.py is the
 * reference writer.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct Settings {
  std::string wifi_ssid;
  std::string wifi_password;
  std::string hostname;        /* mDNS and NetBIOS name, without .local */
  std::string static_ip;       /* dotted quad; empty for DHCP */
  std::string gateway, subnet, dns;
  std::string extra_hosts;     /* comma separated, see request_is_trusted() */
  std::string timezone;        /* IANA name, sent to the robots */
  std::string timezone_posix;  /* POSIX rule, for the board's own clock */
  std::string ota_password;    /* empty: updates over Wi-Fi stay off */
  std::string tls_certificate; /* PEM */
  std::string tls_private_key; /* PEM, unencrypted */
};

/* Where the settings in use came from, for the /esp page. */
enum class SettingsSource { Compiled, Partition };

constexpr size_t SETTINGS_HEADER_BYTES = 16;
constexpr uint8_t SETTINGS_FORMAT_VERSION = 1;

/* Read the settings partition and the compiled values, once at boot,
   before anything uses settings(). */
void settings_init();
/* The settings in use. */
const Settings& settings();
SettingsSource settings_source();
/* Why the partition's settings were not used, empty when they were or
   when the partition is blank. Shown on the /esp page. */
const std::string& settings_problem();

/* Parse a settings partition image over `base`: values in it replace
   those in `base`. Returns false with `problem` set when the image is
   blank (problem empty) or invalid (problem says why). Exposed for tests. */
bool parse_settings_image(const uint8_t* image, size_t size, const Settings& base, Settings& out,
                          std::string& problem);

/* CRC-32 as zlib.crc32() and the JavaScript flasher compute it. */
uint32_t settings_crc32(const uint8_t* data, size_t size);
