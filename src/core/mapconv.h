/*
 * Vacuula ESP32, map conversion
 *
 * Author: Aigis (P.R_Aigis), 2026
 * Port of upstream server/src/vacuula_server/gen4/map_utils.py (Vacuula 1.1.1, unchanged since 1.1.0).
 *
 * The robot uploads two maps per run as zlib-compressed binary PGM images,
 * 2000 x 2000 pixels each:
 *   floor map (rank_binary)  LIDAR map: free floor, walls, unknown
 *   path map  (real_binary)  where the robot drove, one value per pass
 * The web app draws them from run-length-encoded JSON (floormap.json and
 * runmap.json upstream). This module produces that JSON byte for byte as
 * upstream's json.dump() writes it, tested against upstream's own code in
 * tests/compare_mapconv.py.
 *
 * Unpacked, a map is 4 MB, so everything here works row by row straight
 * from the compressed data and never holds a whole map in memory.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

struct PgmHeader {
  int width = 0, height = 0, maxval = 0;
  int bytes_per_pixel = 0;  /* 1 when maxval < 256, else 2 (big-endian) */
  size_t pixel_offset = 0;  /* index of the first pixel byte */
};

/* Parse a binary (P5) PGM header from the start of decompressed data, the
   way upstream's _read_pgm_pixels() does. False if the data isn't a PGM,
   more bytes are needed, or the size is outside 1..MAP_MAX_DIMENSION. */
bool pgm_parse_header(const uint8_t* data, size_t length, PgmHeader& header);

/* upstream extract_metadata(): the "key=value" tokens of the second line
   ("# Neato metadata: origin_x=-40000 ... alignment=0.008727"). Values are
   kept as the text Python's json.dumps would write for them. */
using PgmMetadata = std::vector<std::pair<std::string, std::string>>;
PgmMetadata pgm_extract_metadata(const uint8_t* data, size_t length);
/* Numeric value of one metadata entry, 0 if missing. */
double pgm_metadata_number(const PgmMetadata& metadata, const char* key, bool* found = nullptr);

/* Decompress a .pgm.nz and deliver it one row at a time. `head` is every
   byte before the pixels (magic, comments, size). Rows are raw bytes,
   width * bytes_per_pixel long. A callback returning false stops early. */
struct PgmRowReader {
  std::function<bool(const PgmHeader& header, const uint8_t* head, size_t head_length)> on_header;
  std::function<bool(int row_index, const uint8_t* row)> on_row;
  bool run(const uint8_t* compressed, size_t compressed_length, std::string* error = nullptr);
};

/* Receives output text in chunks; returns false to stop (client gone). */
using TextOut = std::function<bool(const char* text, size_t length)>;

enum class MapKind { Floor, Path };

/* Write floormap.json (Floor) or runmap.json (Path) for a compressed map.
   `tail` is inserted before the final '}': GET /maps/<id> appends
   in_maps_list and base there, like upstream's get_map(). */
bool map_to_json(MapKind kind, const uint8_t* compressed, size_t compressed_length, const TextOut& out,
                 const std::string& tail, std::string* error = nullptr);

/* The header facts maps.create stores with a floor plan. */
struct MapFacts {
  bool ok = false;
  int width = 0, height = 0, maxval = 0;
  PgmMetadata metadata;
};
MapFacts map_facts(const uint8_t* compressed, size_t compressed_length);
