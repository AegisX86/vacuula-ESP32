/*
 * Vacuula ESP32, map converter command-line tool
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Runs the firmware's map converter on a PC, for tests/compare_mapconv.py.
 *   tool_mapconv floor|path <file.pgm.nz>   JSON on stdout
 */
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

#include "../src/core/mapconv.h"

int main(int argc, char** argv) {
  if (argc != 3 || (strcmp(argv[1], "floor") != 0 && strcmp(argv[1], "path") != 0)) {
    fprintf(stderr, "usage: %s floor|path <file.pgm.nz>\n", argv[0]);
    return 2;
  }
  std::ifstream file(argv[2], std::ios::binary);
  if (!file) {
    fprintf(stderr, "cannot open %s\n", argv[2]);
    return 2;
  }
  std::string compressed((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  MapKind kind = strcmp(argv[1], "floor") == 0 ? MapKind::Floor : MapKind::Path;
  std::string error;
  bool converted = map_to_json(
      kind, reinterpret_cast<const uint8_t*>(compressed.data()), compressed.size(),
      [](const char* data, size_t length) { return fwrite(data, 1, length, stdout) == length; }, "", &error);
  if (!converted) {
    fprintf(stderr, "error: %s\n", error.c_str());
    return 1;
  }
  return 0;
}
