/*
 * Vacuula ESP32, small shared helpers
 *
 * Author: Aigis (P.R_Aigis), 2026
 */
#include "util.h"

#include <dirent.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>

/* ---- Identifiers and time -------------------------------------------- */

std::string uuid4() {
  uint8_t bytes[16];
  plat::fill_random(bytes, sizeof(bytes));
  bytes[6] = (bytes[6] & 0x0F) | 0x40;  /* version 4 */
  bytes[8] = (bytes[8] & 0x3F) | 0x80;  /* RFC 4122 variant */
  char text[37];
  snprintf(text, sizeof(text), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", bytes[0],
           bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8], bytes[9], bytes[10],
           bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
  return text;
}

std::string now_iso_utc() {
  struct timeval now;
  gettimeofday(&now, nullptr);
  time_t seconds = now.tv_sec;
  struct tm utc;
  gmtime_r(&seconds, &utc);
  char text[96];
  snprintf(text, sizeof(text), "%04d-%02d-%02dT%02d:%02d:%02d.%06ldZ", utc.tm_year + 1900, utc.tm_mon + 1,
           utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec, (long)now.tv_usec);
  return text;
}

bool clock_is_set() { return time(nullptr) > 1700000000; }

/* Days since 1970-01-01 for a calendar date, from Howard Hinnant's
   date algorithms (http://howardhinnant.github.io/date_algorithms.html).
   Used instead of timegm(), which newlib on the ESP32 doesn't promise. */
static int64_t days_from_civil(int64_t year, unsigned month, unsigned day) {
  year -= month <= 2;
  const int64_t era = (year >= 0 ? year : year - 399) / 400;
  const unsigned year_of_era = static_cast<unsigned>(year - era * 400);
  const unsigned day_of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
  const unsigned day_of_era = year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
  return era * 146097 + static_cast<int64_t>(day_of_era) - 719468;
}

int utc_offset_minutes() {
  /* struct tm on newlib has no tm_gmtoff, so the offset is worked out by
     reading local time back as if it were UTC and taking the difference. */
  time_t now = time(nullptr);
  struct tm local;
  localtime_r(&now, &local);
  int64_t local_as_utc = days_from_civil(local.tm_year + 1900, local.tm_mon + 1, local.tm_mday) * 86400 +
                         local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec;
  return static_cast<int>((local_as_utc - static_cast<int64_t>(now)) / 60);
}

/* ---- Robot message helpers ---------------------------------------------- */

static int base64_value(char symbol) {
  if (symbol >= 'A' && symbol <= 'Z') return symbol - 'A';
  if (symbol >= 'a' && symbol <= 'z') return symbol - 'a' + 26;
  if (symbol >= '0' && symbol <= '9') return symbol - '0' + 52;
  if (symbol == '+' || symbol == '-') return 62;  /* '-' and '_' are the URL-safe alphabet */
  if (symbol == '/' || symbol == '_') return 63;
  return -1;
}

long base64_decode_inplace(char* text, size_t length) {
  uint8_t* out = reinterpret_cast<uint8_t*>(text);
  size_t write_position = 0;
  uint32_t bit_buffer = 0;
  int bits_in_buffer = 0;

  for (size_t read_position = 0; read_position < length; read_position++) {
    char symbol = text[read_position];
    if (symbol == '\\') {
      /* A JSON escape inside the string. "\/" is a plain '/' that some
         encoders escape; anything else ("\n" line breaks) is skipped. */
      if (read_position + 1 >= length) continue;
      char escaped = text[++read_position];
      if (escaped != '/') continue;
      symbol = '/';
    }
    if (symbol == '=') break;  /* padding: end of data */
    if (symbol == ' ' || symbol == '\n' || symbol == '\r' || symbol == '\t') continue;
    int value = base64_value(symbol);
    if (value < 0) return -1;
    bit_buffer = (bit_buffer << 6) | static_cast<uint32_t>(value);
    bits_in_buffer += 6;
    if (bits_in_buffer >= 8) {
      bits_in_buffer -= 8;
      /* write_position always trails read_position, so this never
         overwrites text that hasn't been read yet */
      out[write_position++] = static_cast<uint8_t>((bit_buffer >> bits_in_buffer) & 0xFF);
    }
  }
  return static_cast<long>(write_position);
}

static bool is_json_whitespace(char symbol) { return symbol == ' ' || symbol == '\t' || symbol == '\r' || symbol == '\n'; }

char* find_json_string_value(char* buffer, size_t buffer_length, const char* key, size_t* value_length) {
  const std::string needle = std::string("\"") + key + "\"";
  const size_t needle_length = needle.size();
  if (buffer_length < needle_length) return nullptr;

  for (size_t start = 0; start + needle_length <= buffer_length; start++) {
    if (buffer[start] != '"' || memcmp(buffer + start, needle.data(), needle_length) != 0) continue;
    size_t position = start + needle_length;
    while (position < buffer_length && is_json_whitespace(buffer[position])) position++;
    if (position >= buffer_length || buffer[position] != ':') continue;  /* matched a value, not a key */
    position++;
    while (position < buffer_length && is_json_whitespace(buffer[position])) position++;
    if (position >= buffer_length || buffer[position] != '"') return nullptr;  /* not a string value */
    position++;

    const size_t value_start = position;
    while (position < buffer_length && buffer[position] != '"') {
      if (buffer[position] == '\\') position++;  /* step over the escaped character */
      position++;
    }
    if (position >= buffer_length) return nullptr;  /* unterminated string */
    *value_length = position - value_start;
    return buffer + value_start;
  }
  return nullptr;
}

/* ---- Files ------------------------------------------------------------- */

std::string safe_path_component(const std::string& text) {
  std::string out;
  for (char symbol : text) {
    if (out.size() >= 64) break;
    bool allowed = (symbol >= 'a' && symbol <= 'z') || (symbol >= 'A' && symbol <= 'Z') ||
                   (symbol >= '0' && symbol <= '9') || symbol == '-' || symbol == '_' || symbol == '.';
    out += allowed ? symbol : '_';
  }
  if (out.empty() || out == "." || out == "..") out = "_";
  return out;
}

bool is_safe_identifier(const std::string& text, size_t max_length) {
  if (text.empty() || text.size() > max_length || text[0] == '.') return false;
  for (char symbol : text) {
    bool allowed = (symbol >= 'a' && symbol <= 'z') || (symbol >= 'A' && symbol <= 'Z') ||
                   (symbol >= '0' && symbol <= '9') || symbol == '-' || symbol == '_' || symbol == '.';
    if (!allowed) return false;
  }
  return true;
}

bool is_printable_ascii(const std::string& text, size_t max_length) {
  if (text.empty() || text.size() > max_length) return false;
  for (char symbol : text)
    if (symbol < 0x20 || symbol > 0x7E) return false;
  return true;
}

bool mkdirs(const std::string& path) {
  /* mkdir -p: create each missing component in turn */
  std::string current;
  size_t position = 0;
  if (!path.empty() && path[0] == '/') {
    current = "/";
    position = 1;
  }
  while (position <= path.size()) {
    size_t slash = path.find('/', position);
    if (slash == std::string::npos) slash = path.size();
    if (slash > position) {
      if (!current.empty() && current.back() != '/') current += '/';
      current += path.substr(position, slash - position);
      struct stat info;
      if (stat(current.c_str(), &info) != 0 && mkdir(current.c_str(), 0755) != 0 && errno != EEXIST) return false;
    }
    position = slash + 1;
  }
  return true;
}

bool remove_tree(const std::string& path) {
  struct stat info;
  if (stat(path.c_str(), &info) != 0) return true;  /* already gone */
  if (!S_ISDIR(info.st_mode)) return unlink(path.c_str()) == 0;

  DIR* directory = opendir(path.c_str());
  if (directory) {
    struct dirent* entry;
    while ((entry = readdir(directory)) != nullptr) {
      if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
      remove_tree(path + "/" + entry->d_name);
    }
    closedir(directory);
  }
  return rmdir(path.c_str()) == 0;
}

bool write_file(const std::string& path, const void* data, size_t size) {
  const std::string temporary_path = path + ".tmp";
  FILE* file = fopen(temporary_path.c_str(), "wb");
  if (!file) return false;

  const uint8_t* position = static_cast<const uint8_t*>(data);
  size_t remaining = size;
  while (remaining > 0) {
    size_t chunk = remaining > 4096 ? 4096 : remaining;
    if (fwrite(position, 1, chunk, file) != chunk) {
      fclose(file);
      unlink(temporary_path.c_str());
      return false;
    }
    position += chunk;
    remaining -= chunk;
  }
  if (fclose(file) != 0) {
    unlink(temporary_path.c_str());
    return false;
  }
  /* LittleFS rename() won't replace an existing file, so remove it first.
     A power cut between the two leaves only the .tmp, which is still the
     complete new version. */
  unlink(path.c_str());
  return rename(temporary_path.c_str(), path.c_str()) == 0;
}

bool read_file(const std::string& path, std::string& out, size_t max_bytes) {
  FILE* file = fopen(path.c_str(), "rb");
  /* No file but a .tmp: power was lost between write_file()'s unlink and
     rename, and the .tmp is the complete new version. */
  if (!file) file = fopen((path + ".tmp").c_str(), "rb");
  if (!file) return false;
  out.clear();
  char chunk[1024];
  size_t got;
  while ((got = fread(chunk, 1, sizeof(chunk), file)) > 0) {
    out.append(chunk, got);
    if (out.size() > max_bytes) {
      fclose(file);
      out.clear();
      return false;
    }
  }
  fclose(file);
  return true;
}

bool file_exists(const std::string& path) {
  struct stat info;
  return stat(path.c_str(), &info) == 0;
}
