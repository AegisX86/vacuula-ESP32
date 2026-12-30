/*
 * Vacuula ESP32, per-installation settings
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Design notes:
 *   A settings image is all or nothing. One bad value rejects the whole
 *   image, with the reason on the /esp page, because half-applied settings
 *   (new Wi-Fi name, old password) would be harder to understand than none.
 *
 *   Every value is checked here, once, so the code that uses them can
 *   trust them: a hostname goes into mDNS, a timezone is sent to the
 *   robots, a certificate is handed to mbedTLS.
 */
#include "settings.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <set>
#include <vector>

#include "config.h"
#include "jsonx.h"
#include "log.h"
#include "platform.h"

static const char* TAG = "settings";

namespace {

/* Largest payload accepted. A 4096-bit RSA certificate and key, the
   largest anyone should use, come to under 6 KB. */
constexpr size_t MAX_PAYLOAD_BYTES = 32 * 1024;
constexpr size_t MAX_PEM_BYTES = 8 * 1024;

Settings current_settings;
SettingsSource current_source = SettingsSource::Compiled;
std::string current_problem;

uint32_t read_little_endian(const uint8_t* bytes) {
  return static_cast<uint32_t>(bytes[0]) | static_cast<uint32_t>(bytes[1]) << 8 |
         static_cast<uint32_t>(bytes[2]) << 16 | static_cast<uint32_t>(bytes[3]) << 24;
}

/* ---- Checks, one per kind of value ---- */

bool has_byte_below(const std::string& text, unsigned char lowest) {
  for (unsigned char symbol : text)
    if (symbol < lowest) return true;
  return false;
}

bool is_printable_ascii_text(const std::string& text) {
  for (unsigned char symbol : text)
    if (symbol < 0x20 || symbol > 0x7E) return false;
  return true;
}

bool only_characters_from(const std::string& text, const char* allowed) {
  for (char symbol : text)
    if (!strchr(allowed, symbol) || symbol == '\0') return false;
  return true;
}

const char* const LOWER_DIGITS_DASH = "abcdefghijklmnopqrstuvwxyz0123456789-";

bool valid_ipv4(const std::string& text) {
  int parts = 0;
  size_t position = 0;
  while (position <= text.size()) {
    size_t dot = text.find('.', position);
    if (dot == std::string::npos) dot = text.size();
    const std::string part = text.substr(position, dot - position);
    if (part.empty() || part.size() > 3 || !only_characters_from(part, "0123456789")) return false;
    if (part.size() > 1 && part[0] == '0') return false;  /* no octal-looking parts */
    if (std::stoi(part) > 255) return false;
    parts++;
    position = dot + 1;
  }
  return parts == 4;
}

/* Returns "" when the value is acceptable, otherwise why not. */
std::string check_value(const std::string& key, const std::string& value) {
  if (key == "wifi_ssid") {
    /* Any bytes but NUL: SSIDs may be UTF-8, like the user's own */
    if (value.empty() || value.size() > 32 || value.find('\0') != std::string::npos) return "must be 1 to 32 bytes";
  } else if (key == "wifi_password") {
    const bool hex_key = value.size() == 64 && only_characters_from(value, "0123456789abcdefABCDEF");
    if (!value.empty() && !hex_key && (value.size() < 8 || value.size() > 63 || has_byte_below(value, 0x20)))
      return "must be empty (open network), 8 to 63 characters, or 64 hex digits";
  } else if (key == "hostname") {
    if (value.empty() || value.size() > 32 || !only_characters_from(value, LOWER_DIGITS_DASH) ||
        value.front() == '-' || value.back() == '-')
      return "must be 1 to 32 lower-case letters, digits and dashes, not starting or ending with a dash";
  } else if (key == "static_ip" || key == "gateway" || key == "subnet" || key == "dns") {
    if (!value.empty() && !valid_ipv4(value)) return "must be an IPv4 address like 192.168.1.50, or empty";
  } else if (key == "extra_hosts") {
    if (value.size() > 255 || !only_characters_from(value, "abcdefghijklmnopqrstuvwxyz0123456789.-, "))
      return "must be lower-case host names separated by commas, 255 characters at most";
  } else if (key == "timezone") {
    if (value.empty() || value.size() > 64 ||
        !only_characters_from(value, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789/_+-"))
      return "must be an IANA name like America/Los_Angeles";
  } else if (key == "timezone_posix") {
    if (value.empty() || value.size() > 64 || !is_printable_ascii_text(value) || value.find(' ') != std::string::npos)
      return "must be a POSIX TZ rule like PST8PDT,M3.2.0,M11.1.0";
  } else if (key == "ota_password") {
    if (!value.empty() && (value.size() < 8 || value.size() > 64 || !is_printable_ascii_text(value)))
      return "must be empty (updates over Wi-Fi off) or 8 to 64 characters";
  } else if (key == "tls_certificate" || key == "tls_private_key") {
    if (value.size() > MAX_PEM_BYTES) return "is too long";
    for (unsigned char symbol : value)
      if (!((symbol >= 0x20 && symbol <= 0x7E) || symbol == '\n' || symbol == '\r')) return "is not PEM text";
    const bool certificate = key == "tls_certificate";
    if (certificate && value.find("-----BEGIN CERTIFICATE-----") == std::string::npos)
      return "is not a PEM certificate";
    if (!certificate && value.find("PRIVATE KEY-----") == std::string::npos) return "is not a PEM private key";
    if (!certificate && value.find("ENCRYPTED") != std::string::npos)
      return "is password protected; the board needs an unencrypted key";
  }
  return "";
}

std::string* field_for(Settings& settings, const std::string& key) {
  if (key == "wifi_ssid") return &settings.wifi_ssid;
  if (key == "wifi_password") return &settings.wifi_password;
  if (key == "hostname") return &settings.hostname;
  if (key == "static_ip") return &settings.static_ip;
  if (key == "gateway") return &settings.gateway;
  if (key == "subnet") return &settings.subnet;
  if (key == "dns") return &settings.dns;
  if (key == "extra_hosts") return &settings.extra_hosts;
  if (key == "timezone") return &settings.timezone;
  if (key == "timezone_posix") return &settings.timezone_posix;
  if (key == "ota_password") return &settings.ota_password;
  if (key == "tls_certificate") return &settings.tls_certificate;
  if (key == "tls_private_key") return &settings.tls_private_key;
  return nullptr;
}

/* "192, 168, 1, 50" as secrets.h writes it, to "192.168.1.50". Only
   needed when secrets.h sets a static IP. */
[[maybe_unused]] std::string dotted(const int (&parts)[4]) {
  return std::to_string(parts[0]) + "." + std::to_string(parts[1]) + "." + std::to_string(parts[2]) + "." +
         std::to_string(parts[3]);
}

Settings compiled_settings() {
  Settings compiled;
#ifdef WIFI_SSID
  compiled.wifi_ssid = WIFI_SSID;
#endif
#ifdef WIFI_PASSWORD
  compiled.wifi_password = WIFI_PASSWORD;
#endif
  compiled.hostname = VACUULA_HOSTNAME;
#ifdef STATIC_IP
  {
    const int address[4] = {STATIC_IP};
    const int gateway[4] = {STATIC_GATEWAY};
    const int subnet[4] = {STATIC_SUBNET};
    compiled.static_ip = dotted(address);
    compiled.gateway = dotted(gateway);
    compiled.subnet = dotted(subnet);
#ifdef STATIC_DNS
    const int dns[4] = {STATIC_DNS};
    compiled.dns = dotted(dns);
#endif
  }
#endif
  compiled.extra_hosts = VACUULA_EXTRA_HOSTS;
  compiled.timezone = VACUULA_TZ_IANA;
  compiled.timezone_posix = VACUULA_TZ_POSIX;
#ifdef OTA_PASSWORD
  compiled.ota_password = OTA_PASSWORD;
#endif
  compiled.tls_certificate = plat::compiled_cert_pem();
  compiled.tls_private_key = plat::compiled_key_pem();
  return compiled;
}

}  // namespace

uint32_t settings_crc32(const uint8_t* data, size_t size) {
  /* Bitwise; the payload is a few KB and read once per boot */
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t index = 0; index < size; index++) {
    crc ^= data[index];
    for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

bool parse_settings_image(const uint8_t* image, size_t size, const Settings& base, Settings& out,
                          std::string& problem) {
  problem.clear();
  if (size < SETTINGS_HEADER_BYTES) {
    problem = "the settings partition is too small";
    return false;
  }
  if (memcmp(image, "VSET", 4) != 0) {
    /* Erased flash is the normal "no settings" state; anything else is not */
    bool erased = true;
    for (size_t index = 0; index < SETTINGS_HEADER_BYTES; index++) erased &= image[index] == 0xFF;
    if (!erased) problem = "the settings partition holds something that isn't settings";
    return false;
  }
  if (image[4] != SETTINGS_FORMAT_VERSION) {
    problem = "settings format " + std::to_string(image[4]) + " is newer than this firmware understands";
    return false;
  }
  if (image[5] != 0 || image[6] != 0 || image[7] != 0) {
    problem = "the settings use options this firmware doesn't support (flags " + std::to_string(image[5]) + ")";
    return false;
  }
  const uint32_t payload_length = read_little_endian(image + 8);
  if (payload_length == 0 || payload_length > MAX_PAYLOAD_BYTES || payload_length > size - SETTINGS_HEADER_BYTES) {
    problem = "the settings length is impossible";
    return false;
  }
  const uint8_t* payload = image + SETTINGS_HEADER_BYTES;
  if (settings_crc32(payload, payload_length) != read_little_endian(image + 12)) {
    problem = "the settings are damaged (checksum mismatch)";
    return false;
  }
  const char* text = reinterpret_cast<const char*>(payload);
  if (!json_validate(text, payload_length)) {
    problem = "the settings are not valid JSON";
    return false;
  }
  const JsonSpan object = json_span(text, payload_length);
  if (!json_is_object(object)) {
    problem = "the settings are not a JSON object";
    return false;
  }

  Settings merged = base;
  std::set<std::string> seen;
  for (const auto& member : json_members(object)) {
    const std::string& key = member.first;
    if (!seen.insert(key).second) {
      problem = "\"" + key + "\" appears twice";
      return false;
    }
    std::string* field = field_for(merged, key);
    if (!field) {
      /* From a newer flasher, perhaps; harmless to skip */
      VLOGW(TAG, "ignoring unknown setting \"%s\"", key.substr(0, 40).c_str());
      continue;
    }
    if (!json_is_string(member.second)) {
      problem = "\"" + key + "\" must be a string";
      return false;
    }
    const std::string value = json_string(member.second);
    const std::string why = check_value(key, value);
    if (!why.empty()) {
      problem = key + " " + why;
      return false;
    }
    *field = value;
  }

  /* Values that only make sense together */
  if (!merged.static_ip.empty() && (merged.gateway.empty() || merged.subnet.empty())) {
    problem = "static_ip needs a gateway and a subnet";
    return false;
  }
  if (seen.count("tls_certificate") != seen.count("tls_private_key")) {
    problem = "tls_certificate and tls_private_key must be given together";
    return false;
  }
  out = merged;
  return true;
}

void settings_init() {
  current_settings = compiled_settings();
  current_source = SettingsSource::Compiled;
  current_problem.clear();

  std::string image;
  if (!plat::read_settings_area(image)) {
    current_problem = "this board's partition table has no settings partition; flash once over USB to add it";
    VLOGW(TAG, "%s", current_problem.c_str());
    return;
  }
  Settings from_partition;
  if (parse_settings_image(reinterpret_cast<const uint8_t*>(image.data()), image.size(), current_settings,
                           from_partition, current_problem)) {
    current_settings = from_partition;
    current_source = SettingsSource::Partition;
    VLOGI(TAG, "using the settings partition");
  } else if (!current_problem.empty()) {
    VLOGE(TAG, "settings partition not used: %s", current_problem.c_str());
  } else {
    VLOGI(TAG, "settings partition is blank, using compiled-in settings");
  }
  /* Wipe the copy; the settings now live in current_settings only */
  std::fill(image.begin(), image.end(), '\0');
}

const Settings& settings() { return current_settings; }
SettingsSource settings_source() { return current_source; }
const std::string& settings_problem() { return current_problem; }
