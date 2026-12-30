/*
 * Vacuula ESP32, settings image command-line tool
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * Runs the firmware's own settings parser on image files, for the web
 * flasher's tests (tests/flasher/), so the flasher's checks are compared
 * with the parser that has the final say rather than with a copy of it.
 *
 *   tool_settings <image> [<image> ...]
 *
 * Prints one line per image: "= valid", "= blank", or "= invalid <why>".
 * The "= " sets them apart from the firmware's own log lines, which go to
 * the same output. The base is what a release build has compiled in
 * (include/config.h).
 */
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

#include "../src/core/settings.h"
#include "config.h"

int main(int argc, char** argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: %s <image> [<image> ...]\n", argv[0]);
    return 2;
  }
  Settings release_defaults;
  release_defaults.hostname = VACUULA_HOSTNAME;
  release_defaults.timezone = VACUULA_TZ_IANA;
  release_defaults.timezone_posix = VACUULA_TZ_POSIX;

  for (int index = 1; index < argc; index++) {
    std::ifstream file(argv[index], std::ios::binary);
    if (!file) {
      printf("= unreadable\n");
      continue;
    }
    const std::string image((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    Settings parsed;
    std::string problem;
    const bool valid = parse_settings_image(reinterpret_cast<const uint8_t*>(image.data()), image.size(),
                                            release_defaults, parsed, problem);
    if (valid) printf("= valid\n");
    else if (problem.empty()) printf("= blank\n");
    else printf("= invalid %s\n", problem.c_str());
  }
  return 0;
}
