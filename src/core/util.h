/*
 * Vacuula ESP32, small shared helpers
 *
 * Author: Aigis (P.R_Aigis), 2026
 */
#pragma once

#include <ArduinoJson.h>

#include <cstddef>
#include <cstdint>
#include <string>

#include "platform.h"

/* ArduinoJson allocator that keeps documents in PSRAM. Robot messages and
   stored indexes can reach tens of KB, more than internal RAM can spare. */
class BigAllocator : public ArduinoJson::Allocator {
 public:
  void* allocate(size_t size) override { return plat::big_alloc(size); }
  void deallocate(void* block) override { plat::big_free(block); }
  void* reallocate(void* block, size_t size) override { return plat::big_realloc(block, size); }
  static BigAllocator* instance() {
    static BigAllocator allocator;
    return &allocator;
  }
};

/* ---- Identifiers and time ---- */

/* Random version-4 UUID, as Python's uuid.uuid4() would make. */
std::string uuid4();
/* UTC time like Python's isoformat(): 2026-11-02T10:11:12.123456Z */
std::string now_iso_utc();
/* Offset of the configured timezone from UTC right now, DST included. */
int utc_offset_minutes();
/* True once NTP has set the clock (anything after 2023). */
bool clock_is_set();

/* ---- Robot message helpers ---- */

/* Decode base64 in place, writing the bytes over the text they came from
   (output is always shorter than input, so this is safe). Skips whitespace
   and JSON escapes like "\/". Returns the decoded size, or -1 on a
   character that isn't base64. */
long base64_decode_inplace(char* text, size_t length);

/* Find `"key": "value"` in raw JSON text and return a pointer to the first
   character of value, with its length in *value_length. Used to locate the
   map blobs in a multi-megabyte maps.create message without parsing it
   into a JSON document. nullptr if not found or not a string. */
char* find_json_string_value(char* buffer, size_t buffer_length, const char* key, size_t* value_length);

/* ---- Files ---- */

/* Turn any string (robot serial, run id) into a safe single path
   component: letters, digits, '-', '_' and '.' only, at most 64 characters,
   never "." or "..". This is what stops a crafted serial number or URL
   from reaching outside the data directory. */
std::string safe_path_component(const std::string& text);

/* Checks for identifiers that come from outside (robot serials, run ids,
   names). They are refused rather than cleaned up, so two different
   inputs can never end up meaning the same thing. */

/* 1..max_length characters from [A-Za-z0-9._-], not starting with '.'.
   Anything that passes is used unchanged as a file name. */
bool is_safe_identifier(const std::string& text, size_t max_length);
/* 1..max_length printable ASCII characters (0x20..0x7E). */
bool is_printable_ascii(const std::string& text, size_t max_length);

/* POSIX file helpers; on the ESP32 these go through LittleFS. */
bool mkdirs(const std::string& path);
bool remove_tree(const std::string& path);
/* Writes to "<path>.tmp" first and renames it into place, so a power cut
   mid-write leaves the old file intact rather than a truncated one. */
bool write_file(const std::string& path, const void* data, size_t size);
/* False if the file is missing or larger than max_bytes. */
bool read_file(const std::string& path, std::string& out, size_t max_bytes = 256 * 1024);
bool file_exists(const std::string& path);
