/*
 * Vacuula ESP32, platform layer for a PC
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Linux stand-ins for src/core/platform.h, so the core can be tested on a
 * PC: plain malloc for PSRAM, zlib for the ROM inflater,
 * files under VACUULA_DATA (default host_data/) for LittleFS.
 *
 * Environment:
 *   VACUULA_DATA       data directory (default host_data)
 *   VACUULA_CERT_DIR   cert.pem and privkey.pem (default certs)
 *   VACUULA_WEB        the /esp page (default web/index.html)
 *   VACUULA_FS_BYTES   pretend partition size, to test pruning
 */
#include <dirent.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <zlib.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <new>
#include <sstream>
#include <string>

#include "../src/core/platform.h"

namespace plat {

static std::string environment_or(const char* name, const char* fallback) {
  const char* value = getenv(name);
  return value && *value ? value : fallback;
}

void* big_alloc(size_t size) { return malloc(size); }
void* big_realloc(void* block, size_t size) { return realloc(block, size); }
void big_free(void* block) { free(block); }
void* ps_alloc(size_t size) { return malloc(size ? size : 1); }
void ps_free(void* block) { free(block); }

/* A PC has no PSRAM; mbedTLS keeps using malloc() */
bool move_tls_memory_to_psram() { return false; }
bool tls_memory_in_psram() { return false; }

void fill_random(void* buffer, size_t size) {
  uint8_t* position = static_cast<uint8_t*>(buffer);
  while (size > 0) {
    ssize_t got = getrandom(position, size, 0);
    if (got <= 0) continue;  /* interrupted; getrandom never runs dry */
    position += got;
    size -= static_cast<size_t>(got);
  }
}

void console_write(const char* line) {
  fputs(line, stdout);
  fflush(stdout);
}

void prepare_thread(const char*, size_t) {}  /* Linux threads get 8 MB stacks anyway */

static std::string read_whole_file(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  std::stringstream contents;
  contents << file.rdbuf();
  return contents.str();
}

/* VACUULA_CERT_DIR=none stands for a release build, with nothing compiled in */
const char* compiled_cert_pem() {
  static const std::string directory = environment_or("VACUULA_CERT_DIR", "certs");
  static const std::string text = directory == "none" ? "" : read_whole_file(directory + "/cert.pem");
  return text.c_str();
}
const char* compiled_key_pem() {
  static const std::string directory = environment_or("VACUULA_CERT_DIR", "certs");
  static const std::string text = directory == "none" ? "" : read_whole_file(directory + "/privkey.pem");
  return text.c_str();
}

/* The settings partition is a file here. Unset: a board without one. */
bool read_settings_area(std::string& out) {
  const char* path = getenv("VACUULA_SETTINGS");
  if (!path || !*path) return false;
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    out.assign(64 * 1024, '\xFF');  /* a missing file is a blank partition */
    return true;
  }
  out = read_whole_file(path);
  return true;
}

bool erase_settings_area() {
  const char* path = getenv("VACUULA_SETTINGS");
  if (!path || !*path) return false;
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  file << std::string(64 * 1024, '\xFF');
  return static_cast<bool>(file);
}
const char* web_page() {
  static const std::string text = read_whole_file(environment_or("VACUULA_WEB", "web/index.html"));
  return text.c_str();
}

std::string data_dir() { return environment_or("VACUULA_DATA", "host_data"); }

/* Disk usage the way LittleFS would count it: whole 4 KB blocks, plus a
   block per directory. */
static uint64_t tree_usage(const std::string& path) {
  struct stat info;
  if (stat(path.c_str(), &info) != 0) return 0;
  if (!S_ISDIR(info.st_mode)) return ((static_cast<uint64_t>(info.st_size) + 4095) / 4096) * 4096;
  uint64_t total = 4096;
  DIR* directory = opendir(path.c_str());
  if (!directory) return total;
  struct dirent* entry;
  while ((entry = readdir(directory)) != nullptr) {
    if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
    total += tree_usage(path + "/" + entry->d_name);
  }
  closedir(directory);
  return total;
}

bool fs_space(uint64_t& total_bytes, uint64_t& used_bytes) {
  /* default: the data partition of the 8 MB layout */
  total_bytes = strtoull(environment_or("VACUULA_FS_BYTES", "3014656").c_str(), nullptr, 10);
  used_bytes = tree_usage(data_dir());
  return true;
}

size_t inflate_prefix(const uint8_t* source, size_t source_size, uint8_t* out, size_t capacity) {
  z_stream stream;
  memset(&stream, 0, sizeof(stream));
  if (inflateInit(&stream) != Z_OK) return 0;
  stream.next_in = const_cast<Bytef*>(source);
  stream.avail_in = static_cast<uInt>(source_size);
  stream.next_out = out;
  stream.avail_out = static_cast<uInt>(capacity);
  inflate(&stream, Z_SYNC_FLUSH);
  size_t produced = capacity - stream.avail_out;
  inflateEnd(&stream);
  return produced;
}

bool inflate_stream(const uint8_t* source, size_t source_size, InflateSink sink, void* context) {
  z_stream stream;
  memset(&stream, 0, sizeof(stream));
  if (inflateInit(&stream) != Z_OK) return false;
  stream.next_in = const_cast<Bytef*>(source);
  stream.avail_in = static_cast<uInt>(source_size);
  static thread_local uint8_t chunk[32768];
  int result;
  do {
    stream.next_out = chunk;
    stream.avail_out = sizeof(chunk);
    result = inflate(&stream, Z_NO_FLUSH);
    if (result != Z_OK && result != Z_STREAM_END) break;
    size_t produced = sizeof(chunk) - stream.avail_out;
    if (produced && !sink(chunk, produced, context)) {
      result = Z_DATA_ERROR;  /* the sink asked to stop */
      break;
    }
  } while (result != Z_STREAM_END && (stream.avail_in > 0 || stream.avail_out == 0));
  inflateEnd(&stream);
  return result == Z_STREAM_END;
}

void note_robot_receive() {}  /* no status lights on a PC */
void note_robot_send() {}

int64_t uptime_ms() {
  static const auto started = std::chrono::steady_clock::now();
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
}
uint32_t free_internal_heap() { return 0; }
uint32_t min_free_internal_heap() { return 0; }
uint32_t largest_internal_block() { return 0; }
bool internal_memory_available(size_t, size_t) { return true; }  /* a PC has plenty */
void pause_if_busy() {}  /* a PC has no task watchdog */
int stack_unused_bytes() { return -1; }
uint32_t free_psram() { return 0; }
uint32_t largest_psram_block() { return 0; }
int wifi_rssi() { return 0; }
std::string local_ip() { return "127.0.0.1"; }

}  // namespace plat
